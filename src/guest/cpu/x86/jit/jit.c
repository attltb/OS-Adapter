/*
 * jit.c — the basic-block JIT compilation machinery of the JIT CPU.
 *
 * Contents: the code arena (chunked, size-classed, free-binned), the block cache
 * (gpa-keyed, SMC-stamp guarded), the x86-64 emitters (jit_emit_*: EA head, access
 * tails + slow arms, stubs, proc bake), the translator (jit_translate →
 * jit_xlate_fused → jit_fast.inc), the block executor + chain loop (jit_run_block /
 * jit_step_one), and JIT-raised-fault delivery (jit_deliver_fault).
 *
 * jit_run (the loop that drives this) + the IRQ/exception delivery + the
 * region-C PM walk stay in jit.c (move in #6/#7); reached back via the header.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* REG_RIP/REG_RBP/REG_EFL in <ucontext.h> — §x87-silicon-trap 의 SIGFPE 핸들러 */
#include "tools/hist.h"
#include "tools/hyb_meter.h"           /* §hyb-meter */
#include "guest/cpu/x86/cpu_mode.h"   /* §hybrid — vcpu_hybrid_boot */
#include <stdio.h>    /* snprintf */
#endif
#include "guest/cpu/x86/jit/jit_engine.h"
#include "guest/cpu/x86/jit/jit_internal.h"
#include "guest/debug/blkring.h"   /* §blkring-stub */  /* shared decode vocab + de-static'd cross-file handles */
#include "guest/command.h"
#include "guest/bios/sysflash.h"           /* sysflash_covers — 플래시 별칭 블록의 스탬프-없는 캐시 */
#include "guest/cpu/x86/timing/cpu_timing.h"  /* §pacer — 명령 레코드의 사이클 회계 (DESIGN-PACER §5.1) */
#include "guest/cpu/x86/cpu_clock.h"            /* gtsc_read — §pacer 보고 */
#include "guest/cpu/x86/vm/vcpu.h"      /* vcpu_handle_exit — canonical VMEXIT dispatcher (mv_hv_replay) */
#include "guest/cpuid/cpuid.h"
#include "guest/machine.h"   /* §max-floor — max_floor_part_clock */
#include "guest/ioport.h"
#include "guest/mmio.h"
#include "guest/debug/jitrr.h"   /* §dev-direct — 기록/재생이 무장되면 장치 직행을 안 낸다 (읽기값을 region_read 가 적는다) */
#include "fs/meta.h"            /* meta_log_flush — bare-metal jit post-mortem */
#include "tools/debug/config.h" /* DEBUG_META_LOG */
#include "guest/pic/pic.h"
#include "guest/smm.h"        /* smm_rsm — software SMM exit under jit (ih_rsm) */
#include "ui/ui.h"           /* ui_is_guest_paused — §2.8 boundary pause poll */
#include "vm.h"              /* vm_reset_pending — in-jit HLT housekeeping */
#include "host/event.h"      /* host_poll_events / host_wait_for_event — pivot host-event drain */
#include "tools/serial.h"
#include "tools/pmm.h"
#include <sys/mman.h>   /* §arena-va — 코드 아레나의 주소 예약 */
#include <errno.h>      /* §tab-huge — 큰 페이지 풀 모자람 (ENOMEM) 과 자리 겹침 (EEXIST) 을 가른다 */
#include <pthread.h>    /* JIT_PROF — 표본 스레드 */
#include <time.h>
#include "tools/tsc.h"
#include "tools/timer.h"      /* §smc-census — 창을 끊는 주기 타이머 */
#include "tools/perf_counter.h"   /* KVM_PERF — VM exit-cost counters */
#include "tools/debug/checkpoint.h"   /* checkpoint_break — TEST-mode gap halt */
#include <signal.h>                  /* §x87-silicon-trap — SIGFPE 핸들러 */
#include <ucontext.h>
#include "tools/debug/breakpoint.h"   /* bp_set/bp_clear — sweep fault-delivery stop */
#include "guest/debug/wwatch.h"       /* §store-native 게이트 — g_wwatch_hi (쓰기 워치포인트) */
#include "guest/debug/trap.h"        /* 통합 트랩 gcount 스케줄러 (icount) — DESIGN-TRAP §5 */
#include "tools/debug/codepatch_bp.h" /* cpbp_* — TF/DR-free single-step for the snapshot differ */
#include "tools/snapshot.h"           /* snapshot_save_mem / snapshot_mem_equal — diff comparator */
#include "cpu.h"
#include <Zydis/Zydis.h>
#include "guest/cpu/x86/jit/jit_emit.h"  /* bounded x86-64 encoder for the JIT */
/* 블록 번역의 플래그 내리기 · 올리기 · SMC 지연 bail (jem — 정의는 jem 잎 뒤).  jit_emit.h 의 손 판은 proc 굽기 · 고정 스텁이 쓴다. */
static void jb_flags_merge(jit_emit_t *e);
static void jb_flags_load(jit_emit_t *e);
static void jb_flush_flags(jit_emit_t *e, UINT8 *flags_live);
static void jb_bail_if_selfmod_live(jit_emit_t *e, UINT32 committed);
#include <stdlib.h>
#include <stddef.h>          /* offsetof — JIT register-file displacements */
/* ========================================================================= *
 * Basic-block JIT — the native execution layer (docs/cpu/DESIGN-JIT.md).     *
 *                                                                            *
 * A basic block at the current guest RIP is translated to native x86-64 code *
 * (jit_emit.h + the generated emitters), cached, and executed directly.      *
 * Common ops are translated inline with host-EFLAGS reuse (DESIGN-JIT §1.2); *
 * complex ops CALL the C handlers; an instruction the JIT cannot cover ends  *
 * the block and is stepped once on the VM (§1.3).  Arithmetic flags stay     *
 * resident in host RFLAGS at instruction boundaries and are merged into      *
 * c->rflags wherever control goes to C (§2).  A mid-block memory fault bails *
 * with the committed-instruction count; the dispatcher rewinds RIP so the    *
 * faulting instruction is redone and its fault delivered.                    *
 *                                                                            *
 * Blocks are keyed on the physical gpa + mode + entry rip and guarded by the *
 * §smc-guard code-page ledger and the flush epoch (g_dc_gen) shared with the *
 * decode cache, so a guest code-page write or a dcache flush invalidates the *
 * matching native block automatically (§1.5).  IRQs are delivered at block   *
 * boundaries and IRQ windows (§3).                                           *
 * ========================================================================= */

/* JIT enable.  The sole software executor — no compile-time gate, no JIT=0 A/B
 * knob (the jit execution path is retired; a JIT miss freezes at the gap).  Goes
 * FALSE only if the JIT cache fails to allocate (degenerate → hand the guest to VM). */
BOOLEAN g_jit_on        = TRUE;
static BOOLEAN g_jit_stats     = FALSE;   /* JIT_STATS 의 대상이 하나라도 켜졌나 — 계수 «수집» 게이트 (§jit-stats) */
static BOOLEAN g_jst_fire      = FALSE;   /* JIT_STATS=fire — 계수 이정표(10 의 거듭제곱) */
static void    jit_stats_parse(void);
static void    jit_stats_timer(void *arg, UINT64 sched);
/* ── ★§mem-stat — 「메모리 접근이 왜 느린 길로 갔나」 한 줄 (JIT_MEM_STAT=1, 2026-09-18 사용자 요청) ──
 *
 * JIT_STATS 는 줄이 많아 «공해» 라(사용자) 이 노브는 **그 한 줄만** 낸다 — JIT_STATS 없이도 같은 주기(1M JIT 명령)로.
 * 분모(빠른 길 수)는 프로덕션 꼬리에 없다 — 이 노브가 켜져 있을 때만 잔류 꼬리 스텐실에 `inc` 한 줄을 굽는다
 * (`JIT_STORE_NATIVE_STAT` 의 선례: 굽기 «전» 에 노브를 읽는다).  느린 길의 «이유» 는 꼬리의 slow 분기마다 스텁
 * (`mov byte [g_ms_last], 이유 ; jmp slow`)이 적고, 태그 비교 하나에 접힌 여섯 게이트는 C 느린 겹 입구에서 TLB 항목을
 * 다시 봐 가른다 (미스 · 장치/ROM(fast=0) · A/D · 권한 · 걸침).  seg 게이트·AC 는 자리(front_j)에서 같은 스텁.
 * 프로덕션 바이트 불변 (노브 꺼짐 = 오늘 그대로). */
static int g_mem_stat;
enum { MS_TAG = 0, MS_MISS, MS_DEV, MS_AD, MS_PERM, MS_CROSS, MS_LARGE, MS_SEG, MS_WROFF, MS_SMC, MS_LINE128, MS_DESC, MS_MISS_CONFLICT, MS_MISS_VICTIM, MS_N };
static const char *const g_ms_name[MS_N] = { "tag?", "tlb미스(빈)", "장치/ROM", "A/D", "권한", "걸침", "4M", "seg/AC", "wroff", "smc", "128걸침", "desc", "tlb미스(충돌)", "충돌→victim" };
static UINT64 g_ms_fast[2];              /* [wr] 빠른 길 (잔류 꼬리 끝) */
static UINT64 g_ms_devfirst[2];          /* [wr] §mmio-first — 장치 착지가 맞은 수 (그 접근은 잎에서 «장치» 로도 센다) */
static UINT64 g_ms_fast_nr[2];           /* [wr] 빠른 길 (비잔류 옛 꼬리 끝 — xchg MEM 등 RES 비트 없는 접근) */
static UINT64 g_ms_why[2][MS_N];         /* [wr][이유] 느린 길 입구 */
static volatile UINT8 g_ms_last = 0xFF;  /* 자리의 스텁이 적는 «마지막 이유» — C 입구가 소비한다 */
/* 장치/ROM 버킷의 «어디» — gpa 64K 프레임 히스토그램 (창마다 상위 셋을 찍고 비운다).  A0000 창(평면 VRAM, 맞는 slow)인지
 *   LFB/ROM(레버 2 의 구멍)인지를 이 줄이 가른다 (NeoPaint fill 5.26 % 가 첫 손님, 2026-09-18). */
#define MS_FRAMES 8
static struct { UINT32 frame; UINT64 n[2]; } g_ms_dev[MS_FRAMES];
extern UINT64 g_x87_ptr_slow;            /* x87 포인터 느린 팔 (fpu.c 가 센다) */
static UINT32  g_jit_dump_pgoff, g_jit_dump_pgoff_n, g_jit_dump_min;   /* JIT_DUMP_PGOFF · JIT_DUMP_MIN */
static UINT32  g_jit_dump_gpa;            /* JIT_DUMP=<gpa> → 그 블록의 호스트 코드를 찍는다 */
BOOLEAN jit_stats_on(void);              /* JLOGF 게이트 = JIT_STATS=boot (§jit-stats) */
static BOOLEAN g_jit_srchash   = FALSE;   /* src_hash + miss 분류를 계산한다 (JIT_STATS 또는 §smc-census) */

/* §xlate-time — 「미스 종류별로 재번역에 얼마를 쓰나」 (JIT_XLATE_TIME, 기본 꺼짐)
 *
 * ★왜 필요한가.  §smc-census 는 **SMC 미스만** 시간을 잰다.  그런데 실측(2026-08-25)
 *   공명전 Win95 판은 미스의 99.6~99.8% 가 conflict 이고 cold 는 7~48 건뿐이다 —
 *   번역량 거의 전부가 «불필요한 재번역» 인데, 그게 몇 us 인지는 아무도 안 잰다.
 *   비율만으로는 「인덱스를 고쳐서 얼마를 버나」가 안 나온다(§smc-census 를 만든
 *   이유와 같다).  종류별 TSC 를 재서 그 답을 숫자로 만든다.
 *   0=cold 1=conflict 2=smc. */
static int    g_xlt_on;
static UINT64 g_xlt_cyc[3], g_xlt_n[3];
/* §xlt-only — JIT_STATS=xlt: 통계 몫 (srchash · 미스 분류) 없이 번역 시간만.  tr = jit_translate 호출 ·
 *   miss = 미스 처리 전체 (옛 블록 걷기 · 번역 · 등록 — §9.17 측정 창 밖 비용 포함) · pre = 번역 앞 (분류 · 걷기 · 코드 반납).  체인 캐시 미스만 (단일 스텝 캐시는 안 센다). */
static BOOLEAN g_xo_on;
static UINT64  g_xo_tr, g_xo_pre, g_xo_miss, g_xo_n;
/* ── ★§jit-stats — 계측 «대상» 마다 켜고 주기(초)를 따로 준다 (2026-09-24, 사용자 설계) ──────────
 *
 *   JIT_STATS=<대상>[:<초>][,<대상>[:<초>]...]      예) link:5,inval:30 · boot · all:10
 *
 *   boot  부팅 때 한 번 (JLOGF — §ea·§proc …)
 *   fire  계수 이정표 (10 의 거듭제곱마다 — 스텁 자리·핸들러 계수)
 *   core  Δ built/C진입/resets · cache miss(cold/conflict/smc)·coverage gap · 충돌 census
 *   link  Δ §link·OUT 사유·§edge·§inblock           inval  §exact-inval·§imm-patch·스탬프 간격·재번역 시간
 *   res   §res·§insn-bound·§slow-census·§flat-axis·§blk-const   mem  §mem-stat 한 줄·TLB 비우기
 *   term  블록 종결·block-breakers(누적)
 *   ring0 링 0 VM 의 «밖» 시스템콜·exit·KVM 통계 (src/host/ring0.c r0_report) — 그쪽 시계로 찍고 JIT 계수는 안 켠다
 *   xlt   번역 시간만 (§xlt-only — 번역 µs · 미스 처리 전체 µs) — g_jit_stats·srchash 를 안 켠다 (번역 속도 판정 축)
 *   all   전부
 * 주기 기본 10 초.  모르는 대상은 목록을 찍고 멈춘다 — 오타로 «조용히 안 도는» 판이 없게.
 * ★수집 비용은 켜진 대상이 부른다: mem → 굽기 «전» 의 §mem-stat 계수, inval → §xlate-time.
 * ★실패 줄(★★)은 이 노브와 무관하게 늘 찍힌다. */
enum { JST_BOOT, JST_FIRE, JST_CORE, JST_LINK, JST_INVAL, JST_RES, JST_MEM, JST_TERM, JST_FAM, JST_DEV, JST_RING0, JST_XLT, JST_N };
static const char *const g_jst_name[JST_N] = { "boot", "fire", "core", "link", "inval", "res", "mem", "term", "fam", "dev", "ring0", "xlt" };
/* JIT 의 1 s 눈금이 주기로 찍는 대상인가 — boot·fire 는 사건 때, ring0 은 자기 자리(ring0.c)에서 찍는다. */
static inline BOOLEAN jst_jit_periodic(int i) { return i != JST_BOOT && i != JST_FIRE && i != JST_RING0; }
/* ★§fam-count — 시나리오의 «실행된» 명령을 성능 케이스별로 센다 (2026-09-25, 사용자 설계).
 *   케이스 = 오피코드 키(§fam-unk — 이미 읽은 명령 바이트, 디코드 없음) × 모드(리얼·V86·PM16·PM32) · 블록 진입.
 *   런타임 계수는 명령 경계 브릿지(`jit_emit_fam_bridge`)가 `jit_vcpu_t.fam_count` 칸을
 *   `lea +1` 로 올린다 — 블록 안 되돌기·체인과 무관하게 명령마다 한 번.  브릿지는 몸체 «앞» 에 굽고, 칸(변위)은
 *   몸체를 낸 «뒤» 에 채운다(`jit_fam_patch`).  JIT_STATS=fam 일 때만 굽는다(끄면 0 바이트). */
static BOOLEAN     g_fam_on;
static UINT32      g_fam_case;                      /* 지금 번역하는 명령의 케이스 (0·1·2 = 미분류) */
static const char *g_fam_name[JFAM_FAMS];
extern UINT32      g_jit_glue_extra;
static struct { BOOLEAN on; UINT64 period_us, next_us; } g_jst[JST_N];
static BOOLEAN g_jst_periodic;            /* 주기 대상이 하나라도 켜졌나 — 타이머를 건다 */
static void jit_stats_parse(void)
{
    static BOOLEAN done;
    if (done) return;
    done = TRUE;
    const char *e = getenv("JIT_STATS");
    if (!e) return;
    char buf[256];
    snprintf(buf, sizeof buf, "%s", e);
    for (char *tok = strtok(buf, ", "); tok; tok = strtok(NULL, ", ")) {
        UINT64 sec = 10;
        char *colon = strchr(tok, ':');
        if (colon) {
            char *end = NULL;
            *colon = 0;
            sec = strtoull(colon + 1, &end, 10);
            if (!sec || !end || *end) {
                fprintf(stderr, "JIT_STATS: '%s' 의 주기가 초 단위 양의 정수가 아니다\n", tok);
                exit(1);
            }
        }
        int k = -1;
        if (!strcmp(tok, "all")) k = JST_N;
        else for (int i = 0; i < JST_N; i++) if (!strcmp(tok, g_jst_name[i])) { k = i; break; }
        if (k < 0) {
            fprintf(stderr, "JIT_STATS: 모르는 대상 '%s' — 대상:", tok);
            for (int i = 0; i < JST_N; i++) fprintf(stderr, " %s", g_jst_name[i]);
            fprintf(stderr, " all  (형식 <대상>[:<초>][,…])\n");
            exit(1);
        }
        for (int i = (k == JST_N ? 0 : k); i < (k == JST_N ? JST_N : k + 1); i++) {
            g_jst[i].on = TRUE; g_jst[i].period_us = sec * 1000000ull; g_jst[i].next_us = 0;
        }
    }
    if (g_jst[JST_XLT].on) g_jst_periodic = TRUE;
    for (int i = 0; i < JST_N; i++) {
        if (!g_jst[i].on || i == JST_RING0 || i == JST_XLT) continue;
        g_jit_stats = TRUE;
        if (jst_jit_periodic(i)) g_jst_periodic = TRUE;
    }
    g_jst_fire = g_jst[JST_FIRE].on;
    g_mem_stat = g_jst[JST_MEM].on;          /* §mem-stat 계수는 굽기 «전» 에 정해져야 한다 */
    { extern BOOLEAN g_movs_hist_on; g_movs_hist_on = g_jst[JST_MEM].on; }   /* §movs-len */
    g_xlt_on   = g_jst[JST_INVAL].on;        /* §xlate-time — 재번역 시간 */
    g_xo_on    = g_jst[JST_XLT].on;          /* §xlt-only */
    g_fam_on   = g_jst[JST_FAM].on;          /* §fam-count — 브릿지는 굽기 «전» 에 정해져야 한다 */
    if (g_fam_on && g_jit_glue_extra < 32u) g_jit_glue_extra = 32u;   /* §insn-bound — 브릿지 ≈ 22 B */
    g_dev_stat = g_jst[JST_DEV].on;          /* §dev-stat — 포트·MMIO 입구의 계수 */
    dev_tap_set(DEV_TAP_STAT, g_dev_stat);
    char lst[160]; int o = 0;
    for (int i = 0; i < JST_N; i++)
        if (g_jst[i].on)
            o += snprintf(lst + o, sizeof lst - (size_t)o, (i == JST_BOOT || i == JST_FIRE) ? " %s" : " %s:%lus",
                          g_jst_name[i], (unsigned long)(g_jst[i].period_us / 1000000ull));
    serial_printf("[jit] JIT_STATS:%s\n", lst);
}
BOOLEAN jit_stats_on(void) { jit_stats_parse(); return g_jst[JST_BOOT].on; }
BOOLEAN jit_stats_fire_on(void) { jit_stats_parse(); return g_jst_fire; }   /* 다른 번역 단위의 이정표용 */
/* ring0 대상의 주기(초) — 꺼졌으면 0.  ring0.c 가 VM 을 세울 때 한 번 묻는다(보고 자리는 파싱·할당 금지). */
UINT64 jit_stats_ring0_period_s(void) { jit_stats_parse(); return g_jst[JST_RING0].on ? g_jst[JST_RING0].period_us / 1000000ull : 0; }
static BOOLEAN g_jit_env_inited = FALSE;

#include "jit_block.inc"

/* Reason dispatch for a g_jit_exit (the universal "break the jit flow"
 * request — a VM_EXIT analog).  Shared by the per-instruction loop and the JIT
 * chain; defined after jit_irq_eligible (it reads g_jit_irq_enabled),
 * forward-declared here so the chain loop in jit_run_block can call it.
 * deliver_irq: the JIT chain skips the per-instruction §2.5 bottom, so it asks
 * this to also drain+deliver a pending IRQ; the per-instruction loop passes
 * FALSE (its own §2.5 block runs unconditionally right after). */

/* Native code arena (RWX, from the identity-mapped PMM pool — the same
 * host-executable precedent the x87 trampoline relies on).  A CHAIN of chunks
 * : blocks are carved from the current chunk's tail, and when it fills a new
 * chunk is allocated (up to a cap) rather than wiping — so a working set larger
 * than one chunk GROWS instead of triggering the "discard because full" reset.
 * Per-chunk size = env JIT_ARENA_MB (default 16); total ceiling = JIT_ARENA_CAP_MB
 * (default 256), beyond which a hard reset is the rare last resort.  Reclaimed
 * regions (free bins) span all chunks. */
/* ★꼬리 예약: E 종결자의 팔 둘 × (merge 27 + x87 내림 ≈40 + rip 7 + 창 ≈30 + 초인종 12 + jmp 5 + 스텁 ≈40) ≈ 320 B
 *   + 블록 안 되돌기(§7-f)의 공유 나가는 팔 두 벌 ≈ 45 B.  512 로. */
#define JIT_TAIL_RESERVE    512u
#define JIT_BLOCK_CODE_MAX  9000u /* 8192 → 9000 (2026-09-17, expand-down 팔: pusha 최악 8511 B).  맨 클래스 12288 = 9000+1024+2050+192+2 */            /* per-block code cap (inline softmmu fast path
                                              * is ~150B/mem-op on top of the helper CALL) */
typedef struct jit_chunk {
    UINT8 *base; UINT32 size; UINT32 tail; struct jit_chunk *next;
} jit_chunk_t;
static jit_chunk_t *g_jit_chunks;         /* list head                            */
static jit_chunk_t *g_jit_chunk_cur;      /* current tail-carve target            */
static UINT32 g_jit_chunk_bytes = 16u * 1024u * 1024u;   /* per-chunk (JIT_ARENA_MB) */
static UINT32 g_jit_arena_cap   = 256u * 1024u * 1024u;  /* total (JIT_ARENA_CAP_MB) */
static UINT32 g_jit_total_bytes;          /* sum of chunk sizes (cap check)       */
static UINT64 g_jit_grows;                /* chunks allocated beyond the first    */

/* Segregated free list for reclaiming invalidated blocks' code regions.  A
 * block's region is freed back to its size-class bin when its cache slot is
 * reused (SMC-stale / gen-stale / conflict eviction); the next translation of a
 * similar-size block pops it — so steady-state SMC churn recycles in place
 * instead of bumping the tail forever (which forced the "discard because full"
 * wipe).  The bin's free-list link lives in the freed region itself (RW, ≥ 8B).
 * ~1.5× size classes from 16B to the 8192B per-block cap. */
/* ★★맨 위 클래스는 «코드 상한(8192)» 이 아니라 «영역 상한» 이다 — 영역엔 코드 뒤에
 *   원본 트레일러(§exact-bytes, ≤ JIT_MAX_INSN*15 = 960)와 fps 표(≤ JIT_MAX_INSN*4 = 256)가
 *   붙는다.  8192(코드) + 960 + 256 = 9408 이 진짜 최대다.  전엔 맨 클래스가 8192 라
 *   `jit_size_class` 가 need>8192 를 조용히 접어 memcpy 가 옆 영역을 넘겨 썼다 (잔류가
 *   e.len 을 키워 이 경계를 밟았다 — Win95 확률적 크래시, 2026-09-15). */
#define JIT_NCLASS  24u
static const UINT16 g_jit_class_bytes[JIT_NCLASS] = {
    16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768,
    1024, 1536, 2048, 3072, 4096, 6144, 8192, 9472, 12288, 13056, 15360, 19456 };   /* 19456: §stub2 자리 표 (JIT_STS_MAX × 10 + 4) · §prc-k 표 (4 + JIT_PRC_MAX × 4) */   /* 15360: §pacer 출구 사이클 표 (cum 과 같은 크기) */   /* 13056: 블록 머리(≤337 — §chain-revalidate 호출 160 포함)+링크 트레일러(44) 몫 */
/* ★블록 머리(publish 16 + sp_undo 8 + 줄 자검 17×8 + jmp 2 + STALE 6)의 최대 */
#define JIT_PRO_MAX  (16u + 8u + 4u + JIT_MAX_LINES * 20u + 2u + 6u + 27u + 2u + 48u + 8u + 160u)   /* +160: §chain-revalidate 호출 (괄호·집 16·movabs 둘·call) */   /* 줄마다 mov·lea·jrcxz·jmp 20 · ECX 대피/복원 4 · STALE merge 27 · +48+8: JIT_LINK_AUDIT 진입 자검(rip·모드·브래킷·BAD 건너뛰기) */
static void  *g_jit_freebin[JIT_NCLASS];
static UINT64 g_jit_code_reuse;           /* bin pops (churn absorbed in place)    */

static UINT64 g_jit_size_over;             /* need 가 맨 클래스를 넘은 횟수 (있으면 안 된다) */
static int jit_size_class(UINT32 need)
{
    for (int i = 0; i < (int)JIT_NCLASS; i++)
        if (g_jit_class_bytes[i] >= need) return i;
    /* ★맨 클래스(9472)를 넘으면 영역이 need 보다 작아 memcpy 가 넘쳐 쓴다 — 조용히 접지
     *   않는다.  need 는 코드(≤8192)+트레일러(≤1216)라 여기 오면 안 되고, 오면 계측한다.
     *   (호출처가 이 경우 블록을 버려야 하지만, 클래스가 이미 최대를 덮으므로 도달 불가.) */
    g_jit_size_over++;
    return (int)JIT_NCLASS - 1;
}

/* Read-back slot for the memory-read helper (lmem_get writes the loaded value
 * here; single-threaded jit window, so one global suffices). */
static UINT64 g_jit_memscratch;

/* The vcpu (singleton) cached for JIT helpers that need it but aren't passed it
 * — e.g. PUSH/POP, where stack-address size = SS.D is runtime state (not in the
 * block cache key) and must be recomputed each run via vm_seg_is_32bit.  Set at
 * the top of jit_run_one. */
static vcpu_t *g_jit_vcpu;

/* Force jit_translate to cap the block at 1 guest instruction for THIS translate
 * (jit_step_one's cap=1 single-step), independent of markverify.  Unlike
 * markverify it does NOT engage the no-undefined oracle alignment — the single
 * step must run with normal (perf-faithful) emit semantics. */
static BOOLEAN g_jit_force_step1;

/* Block cache — open-addressed single-slot table, dcache-style key hash.  Entry
 * count is a runtime knob (env JIT_CACHE_BITS): a working-set of distinct
 * block-heads larger than the table causes conflict eviction → re-translation.
 *
 * ★기본값 20 (1,048,576 슬롯, 블록 구조체 64 MB).  표가 작업 집합보다 작으면 조용히 무너진다 — 크기마다의 실측:
 *   · Second Reality 복셀 (안쪽 루프 5,230 줄 완전 언롤, experiments/sr-tide.ini, 2026-08-24):
 *       4096 슬롯 conflict 1,661,554 · 13.4 fps  /  65536 슬롯 conflict 4,937 · 34.9 fps
 *   · perfcase 코드 크기 사다리 (pm32, 크기마다 같은 일, 2026-10-11): 2^16 cs256k 14.0 s · cs1m 140 s  /  2^18 2.3 · 7.5 s  /
 *     2^20 2.3 · 3.0 s.  WinBench 96 PT32 [pace] 2^16 0.20 · 2^18 0.36 · 2^20 0.39 (§code-ring 뒤 — 그 전엔 블록이 늘수록 코드가
 *     흩어져 표를 키워도 이득이 없었다).  Doom2 · Quake 는 2^16 대 2^20 이 흔들림 안 (bench-results/20261011-cachebits).
 * ★이 병목은 마이크로벤치가 구조적으로 못 잡는다: BENCH 의 루프는 4096 에 들어간다.
 * Power-of-two so the key hash masks with g_jit_cache_mask. */
static UINT32 g_jit_cache_n    = 1u << 20;
static UINT32 g_jit_cache_mask = (1u << 20) - 1u;
/* ★2-way 집합 연관 (2026-09-26) — 슬롯 [2k, 2k+1] 이 한 집합이다 (`g_jit_set_mask` = mask & ~1).  슬롯 총수는 그대로.
 *   직접사상에서는 뜨거운 두 블록이 한 슬롯을 두고 서로를 쫓아냈다 (Quake: 한 쌍이 conflict 의 절반 — 해시를 바꾸면
 *   다른 쌍이 그 자리를 차지했다).  조회는 way0 → way1 (C·드라이버 같은 순서) — way0 히트는 옛 경로 그대로.
 *   교체는 C 의 미스에서만: 무효·세대 낡은 칸 먼저, 둘 다 살아 있으면 집합마다 번갈아 (`g_jit_set_next`) — 히트에
 *   LRU 를 안 적는다 (드라이버 홉에 저장을 안 더한다).  두 칸이 다 안 맞을 때만 넣으므로 같은 키가 둘일 수 없다. */
static UINT32 g_jit_set_mask   = ((1u << 20) - 1u) & ~1u;
/* ★칸 해시 — 키(gpa · 모드 · 진입 rip)의 셋을 다 섞는다.  rip 을 빼면 같은 바이트에 다른 CS:IP 로 들어오는 별칭(V86 —
 *   Win386 은 콜백마다 다른 seg:off 로 같은 `ARPL` 한 바이트에 들어온다)이 2-way 한 집합을 서로 밀어내 들어올 때마다 다시
 *   번역됐다 (실측 2026-10-11 Win3.1 데스크톱: 미스 10 초 19.6 만 건, 전부 «같은 gpa·모드 · 다른 rip»).  `rip << 5` —
 *   평탄 코드는 rip ≈ gpa 라 그대로 XOR 하면 서로 지운다.  ★드라이버(jit_driver.inc «슬롯·비교») 가 같은 식을 낸다. */
#define JIT_KEY_HASH(gpa, mode, rip) ((gpa) ^ ((gpa) >> 13) ^ ((UINT32)(mode) << 7) ^ ((UINT32)(rip) << 5))
#define JIT_SET_IDX(gpa, mode, rip) (JIT_KEY_HASH(gpa, mode, rip) & g_jit_set_mask)
static UINT8 *g_jit_set_next;                          /* 집합마다 다음 교체 칸 (0/1) */

/* ── Self-modifying block guard ────────────────────────────────────────────────
 * A block bakes each instruction's decode (immediates included) into native code.
 * If the SAME block then stores into its own bytes, the rest of THIS pass still
 * runs the baked form — the SMC stamp is bumped correctly, but only takes effect on
 * the NEXT entry.  Measured 2026-08-06: Win95's KRNL386 DOS-call thunk writes the
 * vector into its own `INT n` immediate and falls through to it, so every call ran
 * the PREVIOUS call's vector (`INT 21h` dispatched via IDT[0x2F]).
 *
 * Detection rides where MMIO is already detected — lmem_put has the gpa in hand, so
 * it costs one subtract and one compare.  The response reuses the existing bail:
 * the store is COMMITTED first, the block returns its instruction index, and the
 * run loop resumes at cum[done + 1] — past the store — so the remainder is
 * re-decoded from the patched bytes.  No new termination reason, and the store
 * never runs twice (what makes it safe next to MMIO).
 *
 * ★Range is the block's BYTES (tag .. tag+nbytes), not its SMC lines.  Lines are
 * 128 B and exist only because the stamp array is line-granular; testing against
 * them over-detects by up to 128x and swept in every store a boot loader makes
 * near the code it is running — measured as FreeDOS wedging at "Booting from Hard
 * Disk...".  The byte range is exact and costs the same.
 *
 * ★Only the JIT store stencil may raise it, via lmem_put_jit.  Plain lmem_put is
 * shared with the JIT AND with handlers called from inside a block, where
 * FALSE means "a fault was raised"; returning FALSE there without a fault corrupts
 * guest state (measured: JemmEx `exception 0D`, garbage EIP). */
/* «지금 도는 블록» — vcpu 의 `cur` 칸(DESIGN-CHAIN §6, `jit_vcpu_t.cur`).  블록 밖이면 NULL. */
static inline const jit_block_t *jit_cur_block(void)
{ return g_jit_active_c ? jit_vcpu_of(g_jit_active_c)->cur : (const jit_block_t *)0; }
static BOOLEAN g_selfmod_hit;     /* the store landed in that block's own bytes   */
/* ★§jitstatics — 놓인 자리 표의 칸 수 (블록 누적 — 방출 상태 `e->*_n` 이 가리킨다 · 명령마다 되감긴다) */
typedef struct {
    UINT8 fpu_live;     /* 호스트 x87 이 게스트 FPU 를 들고 있다 (DESIGN-JIT-X87 M1) */
    UINT8 fps_n;        /* §x87-silicon-trap — 놓인 트랩 가능 자리 수 (`g_fps[]`) */
    UINT8 imp_n;        /* §imm-patch — 놓인 즉치 자리 수 (`g_imp[]`).  같은 되감기 규약 */
    UINT8 ibx_n;        /* ★블록 안 되돌기(DESIGN-CHAIN §7-f)의 나가는 자리 수 (`g_ibx[]`).  같은 되감기 규약 */
    UINT16 sts_n;       /* §stub2 — 놓인 스텁 자리 수 (`g_sts[]`).  같은 되감기 규약 */
    UINT16 prc_n;       /* §opcall — 놓인 proc `call rel32` 자리 수 (`g_prc[]`).  같은 되감기 규약 */
} jit_statics_t;
#define JIT_BRSITE_NONE 0xFFFFFFFFu
/* ★§9.8 — 한 명령의 번역 상태 (되감기 단위 하나).  방출기가 적는 «이 명령의 사실» 이 여기 다 있다 — 되감기 = 명령 머리에서 뜬 사본을
 *   다시 쓴다 (`g_xs = save_xs`).  명령마다 지우는 칸은 번역 고리가 명령 머리에서 지운다. */
typedef struct {
    jit_statics_t    js;          /* 놓인 자리 표의 칸 수 (블록 누적) · x87 상주 */
    jit_insn_facts_t fx;          /* 이 명령의 판정 (그림자 · 창 · 끝 · segw · mode_dirty) — `e->fx` 가 가리킨다 */
    UINT8   edge_n;               /* ★직접 엣지 — E 종결자: 0 아님 · 1 단일 (taken) · 2 조건 (폴스루 · taken) */
    UINT32  edge_brsite;          /* ★조건 종결자가 낸 `jcc rel32` 의 rel32 자리 (블록 안 오프셋 · 없으면 JIT_BRSITE_NONE) — 꼬리가 taken 팔로 채운다 */
    UINT32  edge_ft, edge_tk;     /* E 종결자의 번역 시간 rip 둘 (폴스루 · taken) */
    BOOLEAN term_store;           /* ★§term-smc — 이 블록의 종결자가 저장을 냈다: 블록 꼬리 (팔마다 · 에필로그 앞) 가 `g_selfmod_hit` 를
                                   *   지운다 — 종결자는 나갈 필요가 없고 (막을 다음 명령이 없다), 표지가 체인으로 새면 뒤 블록의 bail 이
                                   *   rip 을 한 칸 더 건너뛴다.  무효화는 저장이 올린 스탬프가 한다. */
    BOOLEAN spundo;               /* §sp-undo — 이 명령이 SP 되돌림 기록을 남긴다 (레시피 6) — 명령 끝에서 번역기가 지운다 */
    BOOLEAN fast_placed;          /* 이 명령을 직접 방출기가 냈다 — 즉치 자리 판정이 본다 */
    BOOLEAN jf_short;             /* 이 명령이 블록에 안 들어간다 — 번역 고리가 블록을 여기서 끝낸다 (다음 블록 머리에서 낸다) */
} jit_xstate_t;
static jit_xstate_t g_xs = { .edge_brsite = JIT_BRSITE_NONE };
static void je_clear_selfmod(jit_emit_t *e)
{
    je_movabs(e, JR_R11, (UINT64)(UINTN)&g_selfmod_hit);
    je_u8(e, 0x41); je_u8(e, 0xC6); je_u8(e, 0x03); je_u8(e, 0x00);   /* mov byte [r11], 0 */
}

/* Guard telemetry.  One line per fire — measured at ~64 per Win95 setup run and 0
 * through a NeoPaint fill, so the volume is negligible and the detail is worth more
 * than a counter: `off` (where in the block the store landed) separates "patched an
 * instruction ahead of us" from a store that merely grazes the block's tail.
 * Capped so a pathological guest cannot turn this into a serial flood. */
static UINT64 g_selfmod_stores, g_selfmod_fires;

/* One line per distinct SITE, not per fire.  A self-modifying site is hot by
 * nature — Win95's KRNL386 thunk fired 68 times from ONE (block, offset), and
 * Duke3D's Build renderer patches its inner loops a couple of times a second — so
 * repeats carry no information and only bury the interesting part.  The table is
 * touched only on a fire (rare by construction), so this costs nothing on the
 * store path.  Overflow past the table just goes quiet: the sites that matter are
 * the ones that appear first. */
#define SELFMOD_SITES  32u
static struct { UINT32 tag, off; } g_selfmod_seen[SELFMOD_SITES];
static UINT32 g_selfmod_nseen;

static void selfmod_report(UINT32 gpa, const jit_block_t *b)
{
    UINT32 off = gpa - b->tag;
    if (b->straddle && off >= 0x1000u - (b->tag & 0xFFFu))           /* §straddle-tail — 꼬리 몫: 블록 상대 오프셋으로 */
        off = (0x1000u - (b->tag & 0xFFFu)) + (gpa - b->tail_pg);
    for (UINT32 i = 0; i < g_selfmod_nseen; i++)
        if (g_selfmod_seen[i].tag == b->tag && g_selfmod_seen[i].off == off) return;
    if (g_selfmod_nseen >= SELFMOD_SITES) return;
    g_selfmod_seen[g_selfmod_nseen].tag = b->tag;
    g_selfmod_seen[g_selfmod_nseen].off = off;
    g_selfmod_nseen++;
    serial_printf("[selfmod] site#%d  gpa=%x  block=%x+%x  off=%x  (fire %lu of %lu stores)\n",
                  (UINT64)g_selfmod_nseen, (UINT64)gpa, (UINT64)b->tag,
                  (UINT64)b->nbytes, (UINT64)off, g_selfmod_fires, g_selfmod_stores);
}

/* DEFERRED variant — for the one shape whose store is NOT the instruction's last
 * effect: mem XCHG emits `store mem` and THEN `reg = old mem value`.  Bailing inside
 * the store would drop that register half.  Here an SMC hit only RAISES the flag and
 * returns TRUE, so the instruction runs to completion; the shape emits
 * je_bail_if_selfmod at the instruction's END, where cum[done+1] is the right resume
 * point.  A genuine fault still returns FALSE and bails immediately (the store did
 * not happen, so the instruction must not continue). */
/* 굽히는 겹의 «그릇 판».  SMC 판정·계수기의 규칙은 `selfmod_note` 한 벌이다. */
static BOOLEAN selfmod_note(BOOLEAN bail);

/* ★SMC 판정 한 벌 — 두 굽힘(즉시·지연)이 같은 규칙을 본다.
 *   `bail` 이 「그 블록 자기 바이트를 쳤을 때 되감나」다: 지연판은 명령을 끝까지
 *   돌려야 해서 FALSE 다 (`lmem_put_jit_defer` 의 머리 주석). */
static BOOLEAN selfmod_note(BOOLEAN bail)
{
    const jit_block_t *b = jit_cur_block();
    g_selfmod_stores++;
    if (b) {
        if (jit_write_hits_cur_block(g_last_store_gpa, g_last_store_len ? g_last_store_len : 1u)
                || (g_last_store_len2 && jit_write_hits_cur_block(g_last_store_gpa2, g_last_store_len2))) {
            g_selfmod_hit = TRUE; g_selfmod_fires++;
            selfmod_report(g_last_store_gpa, b);
            if (bail) return FALSE;                     /* bail: store IS done */
        }
    }
    return TRUE;
}

/* ── ★★§direct-write-note — 「직접 쓰기」가 깔때기 «대신» 부르는 자리 ─────────
 *
 * JIT 이 TLB 가 준 호스트 포인터로 게스트 메모리에 직접 쓰면 `mem_write*` 를 안
 * 지나므로 `dc_note_write` 가 안 돈다.  그래서 여태 그 경우를 **아예 안 맡았다** —
 * 코드 라인이면 slow 로 보냈다 (`dc_range_is_code`).
 *
 * ★그런데 «못 맡을» 이유가 아니었다.  깔때기가 그 자리에서 실제로 하는 일은
 *   **스탬프 증가 하나 + 자기수정 판정** 뿐이고, 그 둘은 주소만 알면 여기서 그대로 할 수 있다.  ∴ 「알릴 수 없으니 딴
 *   길로」가 아니라 **「알리고 그대로 쓴다」**로 바꾼다.
 * ★★규칙의 둘째 사본을 만들지 않는다 — `dc_note_write` 와 `selfmod_note` 를 **그대로**
 *   부른다 (라인 걸침 분해·§exact-inval 링·`[selfmod]` 텔레메트리가
 *   전부 그 안에 있다).  → [[copy_the_rule_not_its_paraphrase]]
 * ★돌려주는 값: TRUE = 그대로 써도 된다.  FALSE = **자기 수정**이다 (지금 도는 블록의
 *   자기 바이트에 떨어졌다) — 호출처가 바일해야 한다.  그 경우는 구조적으로 드물고,
 *   바일이 곧 정답이다 (RIP 이 그 명령에 남고 VM 이 재실행한다).
 * ★스탬프를 «쓰기 전» 에 올린다: 스탬프는 변화 검출기이고 조회는 C 로 돌아간 뒤에
 *   일어나므로 순서가 무관하다.  과다 증가의 대가는 재번역 한 번뿐이다. */
BOOLEAN jit_note_direct_write(UINT32 gpa, UINT32 len)
{
    dc_note_write(gpa, len);            /* §smc-guard 장부 · §pte-watch — 규칙 한 벌 */
    jit_last_store(gpa, len);           /* selfmod_note 의 입력 (lmem_put 이 세우던 것) */
    return selfmod_note(TRUE);
}

/* ★포인터를 «먼저» 주는 쓰기(x87/SIMD 겹)의 판정 둘 — 쓰기는 낸 코드가 나중에 한다.
 *   · 지금 블록의 바이트에 닿나 (구간 [gpa, gpa+len) — 한 페이지 안).  닿으면 호출처는 `g_selfmod_hit` 없이 물러난다.
 *   · §smc-guard 강제에서 보호된 코드 페이지인가 — 그러면 알림이 «쓴 뒤» 여야 해서 staging 으로 받는다. */
/* C 쪽 «쓴 뒤» 판정이 자기 블록 적중을 알린다 (x87/SIMD 되쓰기 · 문자열 벌크) — 받는 쪽은 그 명령 끝에서 k 로 나가는
 *   자리(레시피 2 · 레시피 12 · 겹의 BAIL)다: C 가 표식을 보고 rip 을 k+1 로. */
void jit_selfmod_mark(void) { g_selfmod_hit = TRUE; g_selfmod_fires++; }
BOOLEAN jit_selfmod_pending(void) { return g_selfmod_hit; }
BOOLEAN jit_write_hits_cur_block(UINT32 gpa, UINT32 len)
{
    const jit_block_t *b = jit_cur_block();
    UINT32 last = gpa + len - 1u;
    if (!b || !len) return FALSE;
    if (jit_block_covers(b, gpa) || jit_block_covers(b, last)) return TRUE;
    if ((UINT32)(b->tag - gpa) <= len - 1u) return TRUE;                          /* 블록 머리가 구간 안 */
    return b->straddle && (UINT32)(b->tail_pg - gpa) <= len - 1u;                 /* 걸친 블록의 꼬리 페이지 머리 */
}

/* ══════════════════════════════════════════════════════════════════════════
 * §jit-prof — 「게스트 시간이 어느 코드에 있나」.
 *
 * perf 는 이 상자에서 못 쓴다(perf_event_paranoid=4, 무암호 sudo 없음).  그리고
 * 호스트 프로파일은 JIT 이 만든 익명 코드로 뭉개져 정작 «어느 게스트 루프인가» 를
 * 안 알려준다.  그래서 블록 단위로 센다: 블록 하나가 곧 게스트 코드 한 조각이고,
 * 실행수 × 명령수 가 그 조각이 먹은 게스트 명령 몫이다.
 *
 * 카운터는 블록 구조체가 아니라 «옆 테이블» 에 둔다 — jit_block_t 는 stamp/cum
 * 배열을 품은 큰 구조체라 캐시 지역성이 실행 경로에 직접 걸린다.
 * JIT_PROF=<초> 로 켠다(그 주기마다 상위 20개, 기본 꺼짐). */
#define JPROF_N (1u << 20)                       /* 블록 캐시 기본(2^20)과 같은 수 — 한 번 잡힌 gpa 는 칸을 계속 쥔다 (표가 작으면 부팅 블록이 채워 뒤 앱이 전부 넘침 칸) */
typedef struct { UINT32 tag; UINT32 ninsn; UINT64 hits; UINT64 samples; UINT32 mode; } jprof_ent_t;   /* mode = 블록 모드 워드 + 1 (0 = 빈 칸 아님 표시용) */
/* ★블록 머리 (노브 없으면 0 B): `mov dword [abs32 g_jprof_cur], &칸` + 실행 수 인라인 증가 (`mov r9,[&hits] ; lea r9,[r9+1] ;
 *   mov [&hits],r9` — 플래그 불변 · R9 는 블록 머리에서 빈다, blkring 과 같다).  call 도 rdtsc 도 없다.
 *   시간은 «표본» 이다: 표본 스레드가 JPROF_SAMPLE_US 마다 g_jprof_cur 를 읽어 그 칸의 samples 를 올린다 — 계측 비용이 블록 시간에
 *   안 섞인다.  «지금 칸» 은 다음 머리까지 남으므로 시간 = 블록 + 그 블록이 나가서 부른 것(드라이버 홉 · C · 장치 · HLT 대기).
 *   칸은 번역 때 태그(gpa)로 (16 칸 탐사, 넘치면 넘침 칸 — 보고가 그 몫을 찍는다).  [JPROF_N] = 넘침 칸. */
#define JPROF_SAMPLE_US 100u
jprof_ent_t g_jprof[JPROF_N + 1u];
volatile UINT32 g_jprof_cur;                      /* 머리가 abs32 로 적는다 — 지금 칸의 주소 */
static int    g_jprof_on;
static UINT64 g_jprof_period_us, g_jprof_next_us, g_jprof_nsamp;
static void jit_jprof_init(void);
static UINT32 jprof_slot(UINT32 tag, UINT8 mode, UINT32 ninsn)   /* 번역 때 — 칸의 주소 (abs32) · 칸 = (gpa, 모드) */
{
    UINT32 h = ((tag ^ ((UINT32)mode << 24)) * 2654435761u) & (JPROF_N - 1u);
    for (UINT32 i = 0; i < 16; i++) {
        jprof_ent_t *e = &g_jprof[(h + i) & (JPROF_N - 1u)];
        if (e->ninsn == 0 || (e->tag == tag && e->mode == (UINT32)mode + 1u)) {
            e->tag = tag; e->mode = (UINT32)mode + 1u;
            if (ninsn) e->ninsn = ninsn; else if (!e->ninsn) e->ninsn = 1u;   /* 머리 때는 모른다 — 설치가 채운다 */
            return (UINT32)(UINTN)e; }
    }
    return (UINT32)(UINTN)&g_jprof[JPROF_N];
}

/* 블록 모드 → 보고 부류 (jit_engine.h 의 부류 매크로 그대로) */
static int jprof_clsi(UINT8 m)
{
    if (m & JIT_MODE_VM) return 1;
    if (!(m & JIT_MODE_PE)) return 0;
    if (JIT_IS_FLAT(m)) return 2;
    if (JIT_IS_Z0(m))   return 3;
    if (JIT_IS_ZD(m))   return 4;
    if (JIT_IS_EU32(m)) return 5;
    if (JIT_IS_EU16(m)) return 6;
    if (m & JIT_MODE_AC) return 9;
    return (m & JIT_MODE_IS32) ? 8 : 7;
}
static const char *jprof_cls(UINT8 m)
{
    static const char *const cn[] = { "real", "v86", "FLAT", "Z0", "ZD", "EU32", "EU16", "gen16", "gen32", "genAC" };
    return cn[jprof_clsi(m)];
}
void jit_prof_tick(UINT64 now_us)
{
    if (!g_jprof_on) return;
    if (!g_jprof_next_us) { g_jprof_next_us = now_us + g_jprof_period_us; return; }
    if (now_us < g_jprof_next_us) return;
    g_jprof_next_us = now_us + g_jprof_period_us;

    /* 상위 20개를 «표본» (시간 몫) 으로 뽑는다 · 명령 몫은 «실행수 × 명령수» */
    UINT32 idx[20]; UINT64 val[20]; int n = 0;
    for (UINT32 i = 0; i < JPROF_N; i++) {
        UINT64 v = g_jprof[i].samples;
        if (!v) continue;
        int pos = n;
        while (pos > 0 && val[pos - 1] < v) pos--;
        if (pos >= 20) continue;
        for (int k = (n < 20 ? n : 19); k > pos; k--) { val[k] = val[k-1]; idx[k] = idx[k-1]; }
        val[pos] = v; idx[pos] = i; if (n < 20) n++;
    }
    UINT64 tot = 0, toti = 0, totx = 0;
    for (UINT32 i = 0; i <= JPROF_N; i++) { tot += g_jprof[i].samples; toti += g_jprof[i].hits * g_jprof[i].ninsn; totx += g_jprof[i].hits; }
    serial_printf("[jit-prof] ── 상위 %d 블록 · 표본순 (표본 %lu · 블록 실행 %lu · 게스트 명령 %lu · 넘침 칸 표본 %lu 실행 %lu) ──\n",
                  (UINT64)n, tot, totx, toti, g_jprof[JPROF_N].samples, g_jprof[JPROF_N].hits);
    for (int i = 0; i < n; i++) {
        jprof_ent_t *e = &g_jprof[idx[i]];
        UINT64 ins = e->hits * e->ninsn;
        serial_printf("[jit-prof] gpa=%08x m=%02x %-6s n=%-3u 실행 %-9lu | 시간 %lu.%lu%% (표본 %lu) | 명령 %lu.%lu%%\n",
                      (UINT64)e->tag, (UINT64)(e->mode ? e->mode - 1u : 0u), jprof_cls(e->mode ? (UINT8)(e->mode - 1u) : 0u),
                      (UINT64)e->ninsn, e->hits,
                      tot ? val[i] * 100 / tot : 0, tot ? (val[i] * 1000 / tot) % 10 : 0, val[i],
                      toti ? ins * 100 / toti : 0, toti ? (ins * 1000 / toti) % 10 : 0);
    }
    {   /* §jprof-watch — JIT_PROF_WATCH=<gpa>,… : 순위와 무관하게 그 블록들의 «정확한» 실행 수 (표본 아님).
         *   예: 사각형 복사 루프의 출구 블록 = 복사 한 번에 한 번 → 초당 완성 전송 수. */
        static UINT32 wg[16]; static int wn = -1;
        if (wn < 0) { const char *w = getenv("JIT_PROF_WATCH"); wn = 0;
                      if (w && *w) { char buf[256]; snprintf(buf, sizeof buf, "%s", w);
                          for (char *t = strtok(buf, ","); t && wn < 16; t = strtok(NULL, ",")) wg[wn++] = (UINT32)strtoul(t, NULL, 16); } }
        for (int k = 0; k < wn; k++) {
            UINT64 h = 0;
            for (UINT32 i = 0; i < JPROF_N; i++) if (g_jprof[i].ninsn && g_jprof[i].tag == wg[k]) h += g_jprof[i].hits;
            serial_printf("[jit-prof] watch gpa=%08x 실행 %lu\n", (UINT64)wg[k], h);
        }
    }
    {   /* 부류별 합 — 시간(표본) · 명령 몫.  부류 = 세그 부류(FLAT·Z0·ZD·EU32·EU16·일반) × 리얼/V86/PM16/PM32 */
        static const char *const cn[] = { "real", "v86", "FLAT", "Z0", "ZD", "EU32", "EU16", "gen16", "gen32", "genAC" };
        UINT64 cs[10] = {0}, ci[10] = {0}, cb[10] = {0};
        for (UINT32 i = 0; i < JPROF_N; i++) {
            const jprof_ent_t *e = &g_jprof[i];
            if (!e->ninsn || !e->mode) continue;
            const int k = jprof_clsi((UINT8)(e->mode - 1u));
            cs[k] += e->samples; ci[k] += e->hits * e->ninsn; if (e->hits) cb[k]++;
        }
        for (int k = 0; k < 10; k++)
            if (cs[k] || ci[k])
                serial_printf("[jit-prof] 부류 %-5s 시간 %lu.%lu%% · 명령 %lu.%lu%% · 산 블록 %lu\n", cn[k],
                              tot ? cs[k] * 100 / tot : 0, tot ? (cs[k] * 1000 / tot) % 10 : 0,
                              toti ? ci[k] * 100 / toti : 0, toti ? (ci[k] * 1000 / toti) % 10 : 0, cb[k]);
    }
    for (UINT32 i = 0; i <= JPROF_N; i++) { g_jprof[i].hits = 0; g_jprof[i].samples = 0; }   /* 태그·명령 수는 남긴다 (코드에 구워졌다) */
}
/* 표본 스레드 — JPROF_SAMPLE_US 마다 «지금 칸» 의 표본 +1.  vCPU 스레드와 같은 칸을 만지지만 필드가 다르다(hits ↔ samples) ·
 *   보고의 비우기와 겹치면 표본 하나가 어긋날 뿐이다. */
/* §jprof-tl — JIT_PROF_TL=<frame gpa>,<loop gpa>,… : WHEN in time the given blocks run.  Each 1 ms
 * cell of the timeline gets one character from its ~10 samples: 'F' the frame block ran (the first gpa) ·
 * '#' ≥ half the samples in the loop set (the rest) · '+' some · '.' none.  1000 cells per line, 8 lines.
 * Tells «the loop waits before each frame» (a run of '#' ending at 'F') from «the loop is sprinkled
 * through the work».  Wall-clock samples, so the cells are host ms. */
static UINT32 g_tl_gpa[24]; static int g_tl_n;
#include <sys/stat.h>
static const char *g_tl_file; static volatile int g_tl_reset;
static void tl_file_poll(void);
static void *jprof_sampler(void *arg)
{
    (void)arg;
    struct timespec ts = { 0, (long)JPROF_SAMPLE_US * 1000L };
    static char line[1001]; int col = 0, lines = 0, in_cell = 0, loop_hits = 0, frame_hit = 0;
    UINT64 cell_end = 0;
    for (;;) {
        nanosleep(&ts, NULL);
        const UINT32 cur = g_jprof_cur;
        if (cur) { ((jprof_ent_t *)(UINTN)cur)->samples++; g_jprof_nsamp++; }
        {   static UINT32 tick; if (g_tl_file && (++tick % (1000000u / JPROF_SAMPLE_US)) == 0) tl_file_poll(); }
        if (g_tl_reset) { g_tl_reset = 0; col = lines = in_cell = loop_hits = frame_hit = 0; cell_end = 0; }
        if (g_tl_n && lines < 8) {
            UINT64 now = tsc_now();
            /* 첫 줄은 «틀 블록이 처음 돈 때» 부터 — 부팅 동안 8 줄을 다 쓰지 않게 (게임 장면은 부팅 몇십 초 뒤다) */
            if (!cell_end) {
                if (!cur || ((jprof_ent_t *)(UINTN)cur)->tag != g_tl_gpa[0]) continue;
                cell_end = now + 1000ull * tsc_per_us;
            }
            if (cur) {
                UINT32 tag = ((jprof_ent_t *)(UINTN)cur)->tag;
                if (tag == g_tl_gpa[0]) frame_hit = 1;
                else for (int i = 1; i < g_tl_n; i++) if (tag == g_tl_gpa[i]) { loop_hits++; break; }
            }
            in_cell++;
            if (now >= cell_end) {
                line[col++] = frame_hit ? 'F' : (loop_hits * 2 >= in_cell) ? '#' : loop_hits ? '+' : '.';
                in_cell = loop_hits = frame_hit = 0;
                cell_end += 1000ull * tsc_per_us;
                if (now >= cell_end) cell_end = now + 1000ull * tsc_per_us;
                if (col == 1000) { line[col] = 0; serial_printf("[jprof-tl] %a\n", line); col = 0; lines++; }
            }
        }
    }
    return NULL;
}
static void tl_parse(const char *tl)
{
    char buf[512]; int n = 0; UINT32 g[24];
    snprintf(buf, sizeof buf, "%s", tl);
    for (char *t = strtok(buf, ",\n "); t && n < 24; t = strtok(NULL, ",\n ")) g[n++] = (UINT32)strtoul(t, NULL, 16);
    for (int i = 0; i < n; i++) g_tl_gpa[i] = g[i];
    __atomic_store_n(&g_tl_n, n, __ATOMIC_RELEASE);
}
/* §jprof-tl — JIT_PROF_TL_FILE=<경로>: 같은 목록을 파일에서, 바뀌면 다시 읽는다 (1 초마다).  블록 gpa 는 부팅마다 달라서
 *   (Windows 가 프로그램을 다른 물리 페이지에 올린다) 그 판의 상위 블록을 본 «뒤» 에 걸 수 있어야 한다.  바뀌면 타임라인을 처음부터. */
static INT64 g_tl_file_mt = -1;
static void tl_file_poll(void)
{
    struct stat st;
    if (!g_tl_file || stat(g_tl_file, &st) != 0 || (INT64)st.st_mtime == g_tl_file_mt) return;
    g_tl_file_mt = (INT64)st.st_mtime;
    FILE *f = fopen(g_tl_file, "r"); char buf[512] = {0};
    if (!f) return;
    size_t k = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[k] = 0;
    tl_parse(buf); g_tl_reset = 1;
    serial_printf("[jprof-tl] 목록 다시 읽음 (%d 개)\n", (INT64)g_tl_n);
}
extern UINT64 g_jit_icnt; extern int g_icnt_on;   /* §icnt — 정의는 jprof 머리 곁 */
static void jit_jprof_init(void)
{
    {   const char *ic = getenv("JIT_ICNT"); g_icnt_on = (ic && ic[0] == '1');      /* §icnt */
        if (g_icnt_on && (UINT64)(UINTN)&g_jit_icnt >= 0x80000000ull) { serial_printf("[jit] §icnt — 계수가 2 GB 위다, 끔\n"); g_icnt_on = 0; } }
    const char *ev = getenv("JIT_PROF");
    if (!(ev && *ev)) return;
    if ((UINT64)(UINTN)&g_jprof[JPROF_N] >= 0x80000000ull || (UINT64)(UINTN)&g_jprof_cur >= 0x80000000ull) {
        serial_printf("[jit-prof] ★★칸 표가 2 GB 위다 — abs32 로 못 짚는다, 프로파일 끔\n"); return; }
    {   const char *tl = getenv("JIT_PROF_TL");             /* §jprof-tl */
        if (tl && *tl) tl_parse(tl);
        g_tl_file = getenv("JIT_PROF_TL_FILE");
    }
    g_jprof_period_us = (UINT64)(strtod(ev, NULL) * 1e6);   /* 초 · 소수 허용 (0.02 = 20 ms 창 — 짧은 장면 하나를 따로 보려고) */
    if (!g_jprof_period_us) g_jprof_period_us = 5000000ull;
    pthread_t th;
    if (pthread_create(&th, NULL, jprof_sampler, NULL) != 0) { serial_printf("[jit-prof] ★★표본 스레드를 못 세웠다 — 끔\n"); return; }
    pthread_detach(th);
    g_jprof_on = 1;
    serial_printf("[jit-prof] 켬 — %lu 초마다 상위 블록 · 블록 머리 31 B (지금 칸 저장 + 실행 수) · 시간 = %u us 표본 · 드라이버·체인 그대로\n",
                  g_jprof_period_us / 1000000ull, JPROF_SAMPLE_US);
}

static jit_block_t *g_jit_cache = NULL;
static int jit_crash_dump_proc(const UINT8 *ip);   /* §stkproc 영역 (정의는 proc 굽기 뒤) */
/* ★크래시 덤프 — rip 이 어느 블록의 코드 안인지 찾아 «블록 전체» 를 찍는다 (vmm_main.c 의
 *   crash_handler 가 부른다).  아레나 안의 크래시는 심볼이 없어 rip 주변 32 B 로는 어느 emitter
 *   의 바이트인지 못 읽는다 — 블록 머리부터의 오프셋과 전체 바이트가 있어야 디스어셈블할 수 있다. */
void jit_crash_dump(const void *rip)
{
    const UINT8 *ip = (const UINT8 *)rip; UINT32 i;

    if (!g_jit_cache) return;
    for (i = 0; i < g_jit_cache_n; i++) {
        const jit_block_t *b = &g_jit_cache[i];
        const UINT8 *fn = (const UINT8 *)(UINTN)b->fn;
        if (!b->fn || !b->code_len || ip < fn || ip >= fn + b->code_len) continue;
        serial_printf("[CRASH] jit block #%u tag=%08x mode=%02x ninsn=%u nbytes=%u code_len=%u valid=%u rip@+%u\n",
                (unsigned)i, (unsigned)b->tag, (unsigned)b->mode, (unsigned)b->ninsn, (unsigned)b->nbytes,
                (unsigned)b->code_len, (unsigned)b->valid, (unsigned)(ip - fn));
        serial_printf("[CRASH] block bytes:");
        { UINT32 q; for (q = 0; q < b->code_len; q++) serial_printf("%s%02x", (q % 32u == 0u) ? "\n  " : " ", fn[q]); }
        serial_printf("\n");
        return;
    }
    if (jit_crash_dump_proc(ip)) return;
    serial_printf("[CRASH] rip is not inside any cached jit block\n");
    {   /* 블록·proc 밖 — 게스트 물리 페이지(RWX 인 ROM 섀도·VRAM 타일 등)인가: guest_pages[] 역조회 · 그 자리 바이트 */
        const UINT8 *pg = (const UINT8 *)((UINTN)ip & ~(UINTN)0xFFFu);
        UINT64 n = 0;
        for (UINT64 q = 0; q < g_guest_num_pages; q++)
            if (guest_pages[q] == pg) { serial_printf("[CRASH] rip 페이지 = 게스트 물리 %lx (+%x)\n", q << 12, (UINT64)((UINTN)ip & 0xFFFu)); n++; }
        if (!n) serial_printf("[CRASH] rip 페이지는 guest_pages[] 에 없다\n");
        serial_printf("[CRASH] 바이트@rip-16:");
        for (int q = -16; q < 16; q++) serial_printf(" %02x", (UINT64)ip[q]);
        serial_printf("\n");
    }
}
/* 크래시 덤프 — 블록 링(JIT_BLKRING)이 켜져 있으면 마지막 블록 머리들 (옛 것 → 최근) */
void jit_crash_dump_blkring(void)
{
    if (!g_blkring_on) return;
    const UINT64 n = blkring_count(), slots = blkring_slots(), m = (n < 48u) ? n : 48u;
    const UINT8 *base = blkring_base();
    serial_printf("[CRASH] 블록 링 마지막 %lu 칸 (전체 %lu) — lin cs:sp eax ecx edx\n", m, n);
    for (UINT64 i = n - m; i < n; i++) {
        const UINT8 *r = base + (i % slots) * 20u;
        UINT32 lin, eax, ecx, edx; UINT16 cs, sp;
        __builtin_memcpy(&lin, r, 4); __builtin_memcpy(&cs, r + 4, 2); __builtin_memcpy(&sp, r + 6, 2);
        __builtin_memcpy(&eax, r + 8, 4); __builtin_memcpy(&ecx, r + 12, 4); __builtin_memcpy(&edx, r + 16, 4);
        serial_printf("[CRASH]   %08x %04x:%04x %08x %08x %08x\n", (UINT64)lin, (UINT64)cs, (UINT64)sp, (UINT64)eax, (UINT64)ecx, (UINT64)edx);
    }
}
/* cap=1 single-step block cache (see jit_step_one).  Separate from g_jit_cache
 * because a 1-instruction block differs from the uncapped block at the same RIP.
 * Declared here so jit_flush_all (gen-wrap drop) can reach it. */
#define JIT_STEP_CACHE_N     256u
#define JIT_STEP_CACHE_MASK  (JIT_STEP_CACHE_N - 1u)
static jit_block_t g_jit_step_cache[JIT_STEP_CACHE_N];
static void jit_strict_die(const char *what, const char *detail);
static void win_note_selfkill(UINT32 pg);   /* §win0 — 정의는 창 자리 곁 */
/* §tab-populate — 슬롯 번호로 흩어 짚는 큰 표(블록 표 · SMC 노드 · cover)는 처음부터 채워 둔다.  지연 할당이면 번역이 새 4 KB 를
 *   처음 짚을 때마다 첫 접근 폴트(링 0 VM 이면 EPT 채움까지)를 치른다 — 링(§ring-populate)과 같은 이유.  2 MB 권고는 하지 않는다
 *   (0 채움·압축이 부팅을 늦췄다).  커널이 못 하면 그대로. */
static void jit_tab_populate(void *p, size_t n)
{
    const UINTN a = ((UINTN)p + 4095u) & ~(UINTN)4095u, z = ((UINTN)p + n) & ~(UINTN)4095u;
    if (z > a) (void)madvise((void *)a, (size_t)(z - a), 23 /* MADV_POPULATE_WRITE */);
}
/* ★§gl-fast — 블록 죽음 세대: 블록이 죽거나 (`sg_retire` — 죽는 모든 자리가 지난다) 캐시가 통째로 버려지면 (`jit_flush_all` ·
 *   `dcache_flush`) 하나 는다.  칸이 채울 때의 값과 같으면 칸이 가리키는 블록은 채울 때 그 블록 그대로다 (fn · 키 불변). */
UINT32 g_blk_kill_ep;
/* ★§ras — 복귀 칸 스택.  near CALL (E8 · FF /2) 이 번역 때 «복귀 칸» (자기 다음 명령으로 돌아오는 RET 이 쓸 §gl 칸) 을 하나 받아
 *   실행 때 스택에 민다 (`ras_push`).  near RET (C3 · C2) 의 칸 출구는 GLCHK 대신 GLCHK_RAS 를 불러 꼭대기를 꺼내 그 칸으로 GLCHK 한다
 *   (빈 칸 0 이면 RET 자기 칸).  RET 하나의 칸은 목적지가 호출자마다 바뀌어 빗나가지만 (W1 D 부류 ~20 %), 복귀 칸은 호출 자리마다
 *   하나라 거의 맞는다.  ★예측일 뿐이다 — GLCHK 가 열쇠를 다 대조하니 어긋난 꼭대기 (longjmp · 스택 갈아끼우기 · 감김) 는 빗나갈 뿐이고,
 *   빗나가면 드라이버가 «꺼낸 칸» 을 채운다.  창 판 (§gl) 에서만 · JIT_RAS=0 이 대조군.  W1 (Win98 탐색기) 홉 6.7 → 3.2 /1000 모델
 *   사이클 · 속도 +1.4 % (5 쌍, 2026-11-11). */
static BOOLEAN        g_ras_on;
static UINT32         g_ras[256];                        /* 칸 주소 (아래 2 GB) — 꼭대기 바이트가 감기면 색인도 감긴다 */
static UINT8          g_ras_top;
static UINT64         g_jit_glchk_ras;                   /* GLCHK_RAS 의 주소 — RET 의 칸 출구가 `call [abs32]` 로 부른다 */
static BOOLEAN        g_ras_term_ret;                    /* 번역 고리 — 방금 낸 명령이 near RET 인가 (`jit_emit_gl` 이 읽는다) */
#include "jit_smcguard.inc"   /* §smc-guard — 코드 페이지 보호 모델의 장부 (DESIGN-SMC-PAGE-GUARD 1 단계) */
/* (판정은 `jit_write_hits_cur_block` 옆 주석) */
BOOLEAN jit_sg_write_after(UINT32 gpa)
{
    UINT32 pg = gpa >> 12;
    return g_sg_protbits && pg < g_sg_npg && (g_sg_protbits[pg >> 3] & (1u << (pg & 7))) != 0;
}
void jit_store_native_refresh(void);          /* §store-native (전역 — vga_trace 도 부른다) — 정의는 뒤; census 초기화가 먼저 부른다 */
void jit_load_native_refresh(void);           /* §load-native (읽기 워치) — 정의는 뒤; init·rwatch_arm 이 부른다 */
static void jit_abs32_check(void);   /* §abs32 (DESIGN-CHAIN §8) — 정의는 jit_init 뒤 */
static void jit_build_blkring_stub(void);   /* §blkring-stub — 정의는 jit_driver.inc 뒤 */
static void jit_build_ibridge(void);        /* §ibridge — 정의는 브릿지 곁 */
static UINT8 *g_ibridge_stub[8];            /* §ibridge — 조합 (예산 1 · EIP 2 · 케이스 4) 마다 한 벌 · 칸 0 은 비었다 */
static UINT32 g_ibridge_fd_at;              /* emit/guard.jem `ibridge` — 케이스 칸 변위 즉치의 자리 (몸을 낸 뒤 고친다) */
extern BOOLEAN g_xcount_on;   /* run.c §xcount (early) */
static void jit_flat_attr_init(void);   /* §flat-guard — 정의는 jit_emit_irq_window 앞 */
static void jem_gen_mat_init(void);     /* gen 꼴의 정적 재료 (build/jem_gen.inc) */
static void jf_mat_rm_init(void);       /* 손 꼴 `op reg, [rsi]` 의 정적 재료 (jit_fast.inc) */
static void jf_mat_mi_init(void);       /* 손 꼴 `op [rsi], imm` 의 정적 틀 (jit_fast.inc) */
static UINT64  g_jit_drv_entries;                    /* §link 실측: C→드라이버 진입 (홉 계수는 갔다) */
static UINT64  g_jit_drv_tlb_fills;                  /* §link-tlbfill — 드라이버가 TLB 미스를 체인 안에서 채운 횟수 */
static UINT64  g_jit_drv_xlates;                     /* §drv-xlate — 드라이버가 조회 미스를 체인 안에서 번역한 횟수 */
static UINT64  g_jit_drv_fault_hops;                 /* §fault-hop — 드라이버가 블록 안 폴트를 전달하고 체인 안에서 이어 간 횟수 */
extern UINT64  g_gc_hit, g_gc_miss;                   /* run.c §gate-cache */                   /* §irq-hop — 드라이버가 초인종을 체인 안에서 서비스한 횟수 */
static UINT64  g_jit_chain_saved;                    /* §chain-revalidate — 체인 안에서 스탬프를 갱신해 살린 횟수 */
static UINT64  g_jit_drv_out[8];                    /* §link OUT 사유 census (JIT_STATS) */
static UINT64  g_jit_drv_out2[3]; static BOOLEAN g_jit_drv_out_lookup;
#define JIT_DRV_WHY_N 21u
static UINT8   g_jit_drv_why;                          /* 조회 OUT 의 첫 조건 (`jit_drv_lookup_why`) */
extern UINT8   g_jit_drv_out_site;                     /* jit_driver.inc — 드라이버가 나온 OUT 자리번호 */
static UINT8   g_jit_drv_site;                         /* 그 값 (조회 OUT 때 적어 둔다) */
static UINT64  g_jit_drv_site_n[64];                   /* 깨끗한 히트의 OUT 자리별 수 */
static UINT64  g_jit_drv_why_n[JIT_DRV_WHY_N];         /* 그중 C 가 «깨끗한 히트» 로 본 것의 사유별 수 */
static const char *const g_jit_drv_why_name[JIT_DRV_WHY_N] = {
    "CS-limit", "TLB무효", "TLB태그", "4M", "장치프레임", "A0-RAM밖", "A0-미백킹", "A0-¬P", "A0-프레임",
    "슬롯무효", "gen", "tag", "mode", "rip", "걸침", "스탬프RAM위", "스탬프", "(히트)", "TLB무효·희생자", "TLB태그·희생자",
    "모드더러움" };   /* 조회 OUT 의 C 판정: 미스 · 스탬프 살림 · 깨끗한 히트(★드라이버 결함) */
static BOOLEAN g_jit_link_on;
static void jit_link_axis_init(void); /* §link (네이티브 드라이버) — jit_driver.inc */
static jit_block_t *g_jit_link_from; static UINT32 g_jit_link_tag, g_jit_link_rip; static UINT8 g_jit_link_edge;   /* 직접 엣지 — «엣지로 나온 앞 블록» */
static void jit_block_unlink(jit_block_t *b);   /* 직접 엣지 — 퇴거·재번역 앞에 */
static void jit_link_audit(jit_block_t *b); static BOOLEAN g_jit_link_audit;   /* 직접 엣지 — JIT_LINK_AUDIT */
static UINT8 g_jit_bad_entry;   /* 링크 감사 — 블록 머리의 진입 자검(rip·모드)이 어긋났다 (STALE 로 나와 C 가 죽인다) */
static BOOLEAN g_jit_edge_on;   /* 직접 엣지 — JIT_EDGE (jit_driver.inc 가 읽는다) */
static BOOLEAN g_jit_driver_now;   /* 이번 체인의 축 — jit_run_block 머리에서 센다 (번역 꼬리도 본다: 축이 꺼진 체인은 엣지를 안 낸다) */
extern UINT32 g_a20_mask;

UINT64 g_jit_blocks_built, g_jit_blocks_run, g_jit_code_resets;   /* blocks_run = C 진입 수 (홉 안 블록은 안 센다) */
static UINT64 g_jit_bytes_emit;   /* total host code bytes emitted (avg block size) */
static UINT64 g_jit_insn_built;   /* 번역한 게스트 명령 수 (체인 캐시) — 명령당 호스트 바이트의 분모 */
/* Miss attribution (JIT_STATS only — zero cost when off).  A lookup that isn't a  *
 * hit is classified by SLOT STATE:                                              *
 *   cold     — slot empty or stale gen (compulsory/capacity)                    *
 *   conflict — a DIFFERENT live block occupies the slot (direct-mapped collision)*
 *   smc      — the SAME block, killed by a per-128B-line stamp bump (write).     *
 * smc is further split by re-translate: false = code bytes unchanged (the write  *
 * was NEAR the block, not ON it — what memcmp-revalidation would save), real =   *
 * code bytes actually changed (genuine self-modifying code).                     *
 *                                                                                *
 * ORTHOGONAL axis — translate OUTCOME (g_jit_untrans): a miss whose first op is  *
 * outside the fused set re-translates to NULL and is interpreted one step, never *
 * caching, so it re-misses every visit.  This is a COVERAGE gap, NOT a cache     *
 * event — it must be excluded from "cache miss rate".  It is mostly (but not     *
 * cleanly) a subset of `cold` (an untranslatable RIP usually finds its slot      *
 * empty, but can also land on another block's slot → counted conflict).  Hence   *
 * the two axes are reported separately:                                          *
 *   cache miss rate = built / run        (over JIT-translatable executions)      *
 *   coverage gap    = untrans / lookups  (fused doesn't cover the leading op)    */
static UINT64 g_jit_miss_cold, g_jit_miss_conflict, g_jit_miss_smc;
static UINT64 g_jit_smc_false, g_jit_smc_real;
static UINT64 g_jit_untrans;   /* misses that re-translate to NULL (coverage gap) */

/* ★§page-exec — 「그 코드 페이지가 마지막으로 실행된 때」.  쉬는 코드 페이지를 정리하는 정책(§smc-guard §6 — 쓰기가 오면
 *   N 세대 안 돈 페이지는 풀어 준다)이 읽는다.  도장은 «페이지에 들어올 때» 만 찍는다: 다른 페이지로 가는 엣지는 링크하지
 *   않으므로(`jit_block.inc` 엣지 표 `off == 0`) 페이지 진입은 늘 조회(드라이버 적중 · C 조회)를 지난다.  페이지 안에서
 *   링크로 도는 루프는 초인종으로 C 에 나왔다가 조회로 다시 들어오며 갱신된다.
 *   세대 = 100 ms 타이머가 올리는 `g_cpw_epoch` (0 = 한 번도 안 돌았다). */
#define CPW_EPOCH_US 100000ull
static UINT32 g_cpw_epoch = 1u;
static UINT32 g_cpw_pexec[1u << 20];          /* 물리 4 KB 페이지 → 마지막 진입 세대 (bss — abs32 로 닿는다) */
static inline void cpw_note_exec(const jit_block_t *b)
{
    g_cpw_pexec[b->tag >> 12] = g_cpw_epoch;
    if (b->straddle) g_cpw_pexec[(b->tail_pg >> 12) & 0xFFFFFu] = g_cpw_epoch;
}
static void cpw_epoch_fire(void *arg, UINT64 sched) { (void)arg; (void)sched; g_cpw_epoch++; }
/* §smc-guard §6 — 이 페이지가 `SG_IDLE_EPOCHS` 세대 넘게 진입되지 않았나 (0 = 도장 이후 한 번도 안 들어왔다) */
static BOOLEAN sg_page_idle(UINT32 pg)
{
    return (BOOLEAN)((UINT32)(g_cpw_epoch - g_cpw_pexec[pg & 0xFFFFFu]) > SG_IDLE_EPOCHS);
}
/* §smc-blkcap — 이 페이지의 블록에 상한을 거나: 최근 `SG_KILL_HOT_EPOCHS` 세대 안에 쓰기가 블록을 죽였다 */
static BOOLEAN sg_blkcap_hot(UINT32 pg)
{
    return (BOOLEAN)(g_sg_killep && pg < g_sg_npg && g_sg_killep[pg] && (UINT32)(g_cpw_epoch - g_sg_killep[pg]) <= SG_KILL_HOT_EPOCHS);
}
/* ★§win0 selfkill — 같은 페이지의 블록이 자기 페이지 블록을 무효화한 수 (최근 세대 창 안 · 포화) · 그 마지막 세대.
 *   `WIN_SELFKILL_HOT` 번 이상이고 `SG_KILL_HOT_EPOCHS` 세대 안이면 그 페이지의 번역은 창을 안 쓴다 (판정의 이유는 `win_note_selfkill` 곁). */
#define WIN_SELFKILL_HOT 4u
static UINT8    *g_win_selfkill;
static UINT32   *g_win_selfkill_ep;
static BOOLEAN win_selfkill_hot(UINT32 pg)
{
    return (BOOLEAN)(g_win_selfkill && pg < (1u << 20) && g_win_selfkill[pg] >= WIN_SELFKILL_HOT
                     && (UINT32)(g_cpw_epoch - g_win_selfkill_ep[pg]) <= SG_KILL_HOT_EPOCHS);
}
/* SMC 로 «느린 모양» (상한으로 끊김 · 창 없음) 블록이 이 페이지에 섰다 — 식으면 버릴 목록에 */
static void sg_slowpg_note(UINT32 pg)
{
    if (!g_sg_cutbits || pg >= g_sg_npg || (g_sg_cutbits[pg >> 3] & (1u << (pg & 7)))) return;
    g_sg_cutbits[pg >> 3] |= (UINT8)(1u << (pg & 7));
    g_sg_cutpg[g_sg_cutn++] = pg;
}
/* 경계(체인 머리)에서 세대가 바뀔 때만 — 두 표시가 다 식은 페이지의 블록을 한 번 버린다 (다음 진입이 상한·창 금지 없이 번역한다) */
static void sg_slowpg_decay(void)
{
    static UINT32 ep_;
    UINT32 i = 0, n;
    if (!g_sg_cutn || ep_ == g_cpw_epoch) return;
    ep_ = g_cpw_epoch;
    while (i < g_sg_cutn) {
        UINT32 pg = g_sg_cutpg[i];
        if (sg_blkcap_hot(pg) || win_selfkill_hot(pg) || !sg_kill_page_blocks(pg, &n)) { i++; continue; }   /* 아직 뜨겁다 · 지금 도는 페이지 — 다음에 */
        g_sg_cutbits[pg >> 3] &= (UINT8)~(1u << (pg & 7));
        g_sg_cutpg[i] = g_sg_cutpg[--g_sg_cutn];
        g_sg_decay_pages++;
    }
}
/* Block-breaker opcode histogram (JIT_STATS): the opcode that ENDED a block by     *
 * falling outside the fused set — i.e. the next candidate to absorb into fused.    *
 * Bins: [0..255] = 1-byte opcode, [256..511] = 0F two-byte (256+op2).  Prefixes    *
 * (66/67/seg/LOCK/REP) are walked past so the real opcode is binned; g_jit_break_  *
 * rep counts breaks that carried a F2/F3 (string-op tell, since REP string is      *
 * Zydis-only, outside the custom fast decoder). */
static UINT32 g_jit_break_op[512];
static UINT64 g_jit_break_rep;

/* §block-end — 「블록이 왜 끝났나」.
 *
 * ★왜 필요한가 (2026-08-25).  블록이 어느 장면에서나 짧다(insns/blk 2.4~3.9).  그런데
 * 위의 브레이커 히스토그램은 «fused 밖 오피코드를 만나 끝난» 블록만 센다 — 블록이
 * 끝나는 이유는 그것 말고도 일곱 가지가 더 있고, 아무도 그 분포를 안 쟀다.  그 표의
 * 1위만 보고 「POP m 이 블록을 자르는 주범」이라고 말했다가 다음 장면에서 바로 무너졌다:
 *     Heretic  op 8f 38,304 / 지은 블록 ~490,000 =  8%
 *     koumei   FF/grp   350 / 지은 블록 ~160,000 = 0.2%   ← 지배적인 것이 없다
 * 분모를 안 보고 «1위 대 2위» 를 비교한 것이 오독의 원인이었다.  이 계수기는 분모를
 * 준다: 어느 이유가 실제로 블록을 자르는지, 장면마다. */
#define JEND_BRANCH   0u   /* 분기 종결자가 rip 을 썼다 (JMP/Jcc/CALL/RET/간접/IN·OUT) */
#define JEND_UNCOV    1u   /* fused 밖 오피코드 — 위 히스토그램이 세는 그것 */
#define JEND_ARENA    2u   /* emit 버퍼가 찼다 */
#define JEND_PAGE     3u   /* 시작 페이지를 벗어난다 */
#define JEND_CAP      4u   /* 명령 수 상한 — markverify(1 명령)·이분 예산만 (평시 캡은 없다, 2026-09-17) */
#define JEND_SHADOW   5u   /* shadow 경계 — 그 다음에 IRQ 창이 열려야 한다 */
#define JEND_STRADDLE 6u   /* 페치 창이 모자란다 (페이지 걸침) */
#define JEND_CSLIMIT  7u   /* CS 한계에 걸치는 명령 */
/* ★옛 `JEND_MEMOPS`(memargs 12 칸 소진)는 2026-09-17 에 사건 자체가 사라졌다 — 그릇이 코드
 * 즉치로 가서 블록에 표가 없다.  «fused 밖» 과 «블록 가득» 을 한 칸에 묶지 않는다는 규칙은
 * 그대로다 (아레나 넘침은 JEND_ARENA). */
#define JEND_LINES    8u   /* SMC 스탬프 커버(JIT_MAX_LINES×128B)를 넘길 참이다 */
/* ★「이 명령까지 하고 끊는다」 — `ends_branch` 와 **다르다**: 저건 「종결자가 rip 을
 * 직접 썼다」라 디스패처가 rip 전진을 «건너뛴다».  여기는 rip 이 평범한 누적
 * 모델(cum)이고 블록만 끝난다.  POPF 처럼 IF 를 올려 경계가 필요하지만 rip 은 안
 * 건드리는 명령의 자리다. */
#define JEND_SOFT     9u
#define JEND_N       10u
static const char * const JEND_NAME[JEND_N] = {
    "종결자", "fused밖", "아레나", "페이지", "상한", "shadow", "straddle", "CS한계",
    "라인예산", "연성끝"
};
static UINT64 g_jit_end[JEND_N];
static UINT64 g_jit_end_none;   /* 한 명령도 못 굽고 끝난 번역 (jit 로 떨어진다) */
/* ★§line-clamp — 블록이 JIT_MAX_LINES(8×128B=1024B)를 넘겨 스탬프 커버가 «잘린» 횟수.
 * 그 클램프는 조용하다: 초과분 라인의 SMC 스탬프를 안 들고 가므로, 그 바이트가
 * 패치돼도 무효화가 안 걸린다 = 낡은 코드 실행.  지금은 JIT_MAX_INSN=64 와 짝이라
 * (64×15B=960B < 1024B) 닿지 않는 것이 «전제» 인데, 블록을 길게 만드는 어떤 변경도
 * 그 전제를 깬다.  그래서 0 인지 늘 보이게 센다. */
static UINT64 g_jit_line_clamp;
/* ★§doorbell-jrcxz — 플래그가 «산 채로» 놓인 IRQ 창의 수 (JIT_STATS).  0 이면 그 판은 이 장면에서
 *   한 번도 안 놓인 것이고 그 판의 게이트는 tcpuirq shad_flags 폼뿐이다. */
static UINT64 g_jit_win_jrcxz;

/* ══════════════════════════════════════════════════════════════════════════
 * §conflict-census — 「어느 슬롯에서, 어느 두 블록이 부딪히나」.
 *
 * 블록 캐시는 직접사상 65,536 슬롯이다.  Doom2 게임플레이에서 SMC 미스가 0 이 된 뒤
 * 남은 미스가 **전부 conflict** 였다(5천만 명령당 59,442).  JIT_CACHE_BITS=18 로 키우면
 * 0 이 되는데, 그것만으로는 «용량이 모자란다» 와 «해시가 뭉친다» 를 못 가른다 —
 * 슬롯이 많이 비어 있는데도 몇 자리에 몰리는 것이면 크기가 아니라 인덱스 식 문제다.
 *
 * ★슬롯 결정은 핫패스라 비싼 수단을 못 쓴다.  그러니 고치기 전에 «실제 충돌 패턴» 을
 *   먼저 본다: 점유율(빈 슬롯이 남아 있나) + 상위 충돌 슬롯의 두 태그.
 * 계측은 conflict 경로(이미 느린 길)에서만 돈다. */
#define CONF_N 64u
static struct { UINT32 slot, a, b; UINT64 n; } g_conf[CONF_N];
static UINT32 g_conf_used;
static UINT64 g_conf_drop;
static void conf_note(UINT32 slot, UINT32 old_tag, UINT32 new_tag)
{
    UINT32 lo = (old_tag < new_tag) ? old_tag : new_tag;
    UINT32 hi = (old_tag < new_tag) ? new_tag : old_tag;
    for (UINT32 i = 0; i < g_conf_used; i++)
        if (g_conf[i].slot == slot && g_conf[i].a == lo && g_conf[i].b == hi) { g_conf[i].n++; return; }
    if (g_conf_used >= CONF_N) { g_conf_drop++; return; }
    g_conf[g_conf_used].slot = slot; g_conf[g_conf_used].a = lo;
    g_conf[g_conf_used].b = hi; g_conf[g_conf_used].n = 1; g_conf_used++;
}


/* §exact-bytes — 블록의 «원본 실행 코드» 를 코드 뒤에 붙여 두고, 미스매치 때 그대로
 * 비교한다.  링 방식보다 나은 점이 여럿이다:
 *   · 쓰기 경로 비용이 **0** 이다 (링은 쓰기마다 두 칸을 갱신했다)
 *   · **K 한계가 없다**.  링은 「내 스탬프 이후 K 개」까지만 보므로 그 사이 쓰기가
 *     많으면 포기했다 — 실측 Duke3D 에서 창당 16,000~31,000 이 그렇게 새어나갔고,
 *     간격 분포도 장면마다 달랐다(Doom2 는 C-S=1 이 99.7%, Duke3D 는 62~85%).
 *     K 를 고르는 일 자체가 한 장면에 맞추는 일이 된다.
 *   · 메모리가 더 적다.  링은 라인당 2K 바이트(K=16 이면 32 MB)인데, 이쪽은 블록당
 *     nbytes(평균 ~20 B, 캐시 65,536 슬롯 → 1~2 MB)다.
 *   · 세대·에폭 논증이 통째로 사라진다.  「같나 다르나」뿐이다.
 * ★해시가 아니라 «바이트» 비교여야 한다.  32비트 해시는 검사 1 회당 2^-32 라도 Doom2
 *   한 창이 26만 건이라 몇 시간이면 충돌이 온다 — 그건 조용한 오판이다.
 * ★읽는 경로(mem_read8)가 번역이 본 바이트와 같다는 것은 검증 모드가 이미 실측으로
 *   보였다(Doom2, 창당 26만 건 × 여러 창, 판정 오류 0). */
static BOOLEAN exact_bytes_same(const jit_block_t *b)
{
    const UINT8 *src = jit_block_trl(b);
    for (UINT32 i = 0; i < b->src_len; i++)
        if (src[i] != mem_read8(jit_block_src_gpa(b, i))) return FALSE;
    return TRUE;
}

UINT64 g_jit_cyc_native, g_jit_cyc_xlate;  /* perf attribution (SPEEDTEST) */
/* xlate sub-attribution (SPEEDTEST): decode = fetch15, emit = jit_xlate_fused
 * (fused decode+emit) + trailing flush/epilogue, place = jit_code_alloc + memcpy.
 * Sizes the remaining levers — mem-load fast-path emit is the copy-and-patch
 * target (the next perf round). */
UINT64 g_jit_cyc_decode, g_jit_cyc_emit, g_jit_cyc_place;   /* run.c reports these */
/* §speed-emit — 접근 구멍 해결을 갈래로 잰다 (SPEEDTEST: EA 머리 · 꼬리 · 느린 팔 · 뒤 구멍).
 *   pick·res·acc 칸은 지금 세우는 곳이 없다(늘 0). */
UINT64 g_jit_cyc_pick, g_jit_cyc_res, g_jit_cyc_acc;
UINT64 g_jit_cyc_acc_head, g_jit_cyc_acc_tail, g_jit_cyc_acc_slow, g_jit_cyc_acc_back;   /* back = 뒤 구멍 (res 안, acc 밖) */   /* acc 안: EA 머리 / 꼬리 / 느린 팔 (잔류 앞 구멍 기준) */
#ifdef JIT_SPEEDTEST
#define ACC_T0(v)   UINT64 v = tsc_rdtsc()
#define ACC_ADD(c, v) (c += tsc_rdtsc() - (v))
#else
#define ACC_T0(v)   (void)0
#define ACC_ADD(c, v) (void)0
#endif

/* Gen-wrap / external invalidate: drop every cached block.  Also clears each
 * slot's code_len so the per-slot region is not double-freed afterward (its
 * arena bytes leak until the next hard reset — negligible at the ~4-billion gen-
 * wrap cadence). */
static void wsd_reset(void);
void jit_flush_all(void)
{
    g_blk_kill_ep++;                                  /* §gl-fast */
    g_jit_link_from = (jit_block_t *)0;               /* 전부 죽으니 링크할 앞 블록도 없다 (사슬은 재번역이 새로 짓는다) */
    if (g_jit_cache)
        for (UINT32 i = 0; i < g_jit_cache_n; i++) {
            g_jit_cache[i].valid = 0;
            g_jit_cache[i].code_len = 0;
            g_jit_cache[i].wsite = (UINT8 *)0;            /* §win-site — 블록 바이트와 같이 하드 리셋까지 샌다 */
        }
    /* the cap=1 single-step cache shares the arena — drop it on the same wrap */
    for (UINT32 i = 0; i < JIT_STEP_CACHE_N; i++) {
        g_jit_step_cache[i].valid = 0;
        g_jit_step_cache[i].code_len = 0;
        g_jit_step_cache[i].wsite = (UINT8 *)0;
    }
    wsd_reset();                                      /* §wsite-decay — 자리 기록도 블록 바이트와 같이 샌다 */
    sg_flush_all();                                   /* §smc-guard — 전부 죽었다 */
}

/* Allocate and append a new arena chunk, making it current.  FALSE if the total
 * arena would exceed the cap or the host is out of memory (caller then resets). */
/* ★§arena-va — 블록 사이 엣지는 `jmp rel32` 라 «어느 두 블록의 호스트 코드든 ±2 GB 안» 이 불변식이다.  조각을 그때그때
 *   아무 데나 mmap 하면 사이에 다른 큰 매핑(§win0 의 20 GB 창 예약 · JIT_RECORD 의 64 GB)이 끼어 뒤 조각이 멀리 밀리고, 조각을
 *   넘는 엣지가 전부 링크를 못 해 홉마다 C 로 나왔다 (NeoPaint 채우기 1.8 배, 2026-10-03).  그래서 상한(cap ≤ 2 GB) 전체의 주소를
 *   첫 조각 때 한 번 PROT_NONE 으로 잡아 두고, 조각은 그 안에서 앞에서부터 MAP_FIXED 로 채운다 — 무엇이 끼어도 조각끼리는 닿는다. */
static UINT8 *g_jit_arena_va;
/* ★§code-ring — 블록 코드의 순차 링 (노브 JIT_ARENA_RING_MB, 기본 128 · 0 = 크기 클래스 빈).  빈은 축출된 자리를 아무 데서나 다시 내준다 —
 *   충돌 재번역이 잦은 장면(WinBench PT32: 초당 3 만+)에서 살아 있는 핫 코드가 아레나 전체로 흩어져 iTLB·L1i 가 무너졌다
 *   (IPC 0.73 → 0.54 · L1 iTLB 미스 0.82 → 2.19/k명령 · 아레나를 되감으면 회복, 2026-10-11).  링은 새 블록을 꼬리에 잇대어
 *   놓고 한 바퀴 돌아오면 그 자리의 옛 블록을 죽인다 — 최근에 번역한 (= 지금 도는) 코드가 늘 한데 모인다 (DOSBox 동적 코어의
 *   8 MB 링과 같은 모양).  링은 예약의 상주 페이지 뒤 2 MB 경계에 있다.  창 자리(VM 안 #PF 처리기의 할당)는 조각·빈에 남는다 —
 *   거기서는 블록을 죽일 수 없다. */
static UINT32  g_jit_ring_bytes = 128u << 20;   /* 0 = 끔 (JIT_ARENA_RING_MB=0) — 128 MB: PT32 스윕에서 16·32·64·128 중 가장 빨랐다 */
static UINT8  *g_jit_ring;                  /* 링 바닥 */
UINT8 *g_jit_ring_pub, *g_trl_ring;          /* §trl-split — 링 바닥 사본 (jit_block.inc 가 읽는다) · 평행 트레일러 링 */
static BOOLEAN g_trl_on;
static UINT32  g_jit_ring_tail;             /* 다음에 놓을 자리 (바이트) */
typedef struct { jit_block_t *b; UINT32 off; } jit_ring_rec_t;
static jit_ring_rec_t *g_jit_ring_q;        /* 놓은 순서 = 주소 순서 (한 바퀴 안) — 원형 큐 */
static UINT32  g_jit_ring_qn, g_jit_ring_qh, g_jit_ring_qc;   /* 칸 수 · 머리 · 개수 */
static UINT64  g_jit_ring_kills, g_jit_ring_laps;
/* ★§stkproc·§opproc — 지연 굽기 proc 의 영역: 예약에서 링 «뒤» (블록과 ±2 GB 안 · 링이 꺼져도 같은 자리).  처음 굽을 때 붙인다. */
#define JIT_PROC_AREA (4u << 20)
/* ★§stub-near (12-12) — 고정 proc 페이지 (`g_jit_stub_page` = JIT_STUB_PAGES 쪽 · far_pm · seg_pm · seg_v86 · SPADD/SPSET · 겹 스텁) 도
 *   블록이 `call rel32` 로 부른다 → 예약 안, proc 영역 «뒤».  예전엔 pmm (`mmap(NULL)`) 이라 거리가 운이었다: 새 컴퓨터에서
 *   2.2 GB 떨어진 판이 §opcall 재배치에서 얼었다 (gate tcpuzdw · rel 82cc57ec). */
#define JIT_STUB_AREA (128u * 4096u)   /* = JIT_STUB_PAGES (아래 정의 · jit_build_res_slow_stubs 가 맞춰 본다) */
static UINT8 *g_jit_proc_area;
static BOOLEAN jit_arena_reserve(void)
{
    if (g_jit_arena_va) return TRUE;
    void *r = mmap(NULL, (size_t)g_jit_arena_cap + (4u << 20) + (size_t)g_jit_ring_bytes + JIT_PROC_AREA + JIT_STUB_AREA, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) { jit_strict_die("§arena-va", "코드 아레나 주소 예약 실패"); return FALSE; }
    g_jit_arena_va = (UINT8 *)(((UINTN)r + (2u << 20) - 1u) & ~(UINTN)((2u << 20) - 1u));   /* 2 MB 정렬 — 링이 2 MB 경계에 선다 */
    return TRUE;
}
/* 예약 맨 끝의 상주 페이지 — 조각(앞에서부터 cap 까지)과 ±2 GB 안이고 `jit_arena_hard_reset` 이 안 되감는다.
 *   블록이 `call rel32` 로 부르는 공용 코드(§win-fallback 스텁)가 산다. */
static UINT8 *jit_arena_resident_page(void)
{
    if (!jit_arena_reserve()) return NULL;
    void *at = g_jit_arena_va + g_jit_arena_cap;
    void *r = mmap(at, 4096u, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return (r == at) ? (UINT8 *)r : NULL;
}
static BOOLEAN jit_new_chunk(void)
{
    if (g_jit_total_bytes + g_jit_chunk_bytes > g_jit_arena_cap) return FALSE;
    if (!jit_arena_reserve()) return FALSE;
    jit_chunk_t *ch = (jit_chunk_t *)calloc(1, sizeof *ch);
    if (!ch) return FALSE;
    {   void *at = g_jit_arena_va + g_jit_total_bytes;
        void *r = mmap(at, (size_t)g_jit_chunk_bytes, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (r != at) { free(ch); jit_strict_die("§arena-va", "예약 안에 조각을 못 붙였다"); return FALSE; }
        ch->base = (UINT8 *)r; }
    ch->size = g_jit_chunk_bytes; ch->tail = 0; ch->next = NULL;
    if (!g_jit_chunks) g_jit_chunks = ch;
    else { jit_chunk_t *t = g_jit_chunks; while (t->next) t = t->next; t->next = ch; }
    g_jit_chunk_cur = ch;
    g_jit_total_bytes += ch->size;
    if (g_jit_chunks != ch) g_jit_grows++;        /* not the very first chunk       */
    return TRUE;
}

/* Hard reset — the "discard because full / mode-change" wipe.  Rewinds every
 * chunk's tail (keeping the chunks allocated for reuse), empties every free bin,
 * and invalidates all blocks.  With free-bin reclamation + chunk growth this is the rare
 * last resort (only when the cap is hit), not the routine bound it used to be. */
static void jit_arena_hard_reset(void)
{
    for (jit_chunk_t *ch = g_jit_chunks; ch; ch = ch->next) ch->tail = 0;
    g_jit_chunk_cur = g_jit_chunks;
    for (UINT32 i = 0; i < JIT_NCLASS; i++) g_jit_freebin[i] = NULL;
    jit_flush_all();
    g_jit_code_resets++;
}

/* Allocate a code region of at least `need` bytes (rounded to a size class) from
 * a free bin if possible, else by bumping the current chunk's tail; grow a new
 * chunk when the tail fills, and hard-reset only when the cap blocks growth. */
static UINT8 *jit_code_alloc(UINT32 need, UINT8 *out_cls)
{
    int c = jit_size_class(need);
    if (g_jit_freebin[c]) {                       /* reuse a reclaimed region      */
        UINT8 *r = (UINT8 *)g_jit_freebin[c];
        g_jit_freebin[c] = *(void **)r;           /* unlink (link stored in region) */
        g_jit_code_reuse++;
        *out_cls = (UINT8)c; return r;
    }
    UINT32 csz = g_jit_class_bytes[c];
    if (g_jit_chunk_cur->tail + csz > g_jit_chunk_cur->size) {  /* tail full        */
        if (!jit_new_chunk()) jit_arena_hard_reset();           /* grow, else wipe  */
    }
    UINT8 *r = g_jit_chunk_cur->base + g_jit_chunk_cur->tail;
    g_jit_chunk_cur->tail += csz;
    *out_cls = (UINT8)c; return r;
}

/* Return a block's region to its size-class bin (called when its cache slot is
 * about to be reused; the block already ran to completion and won't run again). */
static void jit_code_free(UINT8 *p, UINT8 cls)
{
    if (g_jit_ring && p >= g_jit_ring && p < g_jit_ring + g_jit_ring_bytes) return;   /* §code-ring — 링 자리는 꼬리가 돌아와 덮는다 */
    *(void **)p = g_jit_freebin[cls];             /* link stored in the region      */
    g_jit_freebin[cls] = p;
}

/* §code-ring — 링을 붙인다 (첫 조각 뒤 한 번).  큐 칸 = 링 / 64 B (블록 영역은 머리·트레일러를 합쳐 그보다 크다 — 차면 머리부터 죽인다). */
static BOOLEAN jit_ring_init(void)
{
    if (!g_jit_ring_bytes || g_jit_ring) return TRUE;
    if (!jit_arena_reserve()) return FALSE;
    UINT8 *at = g_jit_arena_va + g_jit_arena_cap + (2u << 20);
    void *r = mmap(at, (size_t)g_jit_ring_bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (r != (void *)at) { jit_strict_die("§code-ring", "예약 안에 링을 못 붙였다"); return FALSE; }
    /* ★§ring-populate — 링을 처음부터 채워 둔다 (2 MB 페이지 권고 + 쓰기 채움).  안 채우면 블록이 링을 처음 덮어 가는 동안
     *   새 4 KB 마다 첫 접근 폴트(링 0 VM 이면 중첩 페이지 표 채움까지)가 번역의 배치 단계에 얹혔다 — 번역 10 % 가 배치에서
     *   ~10 µs (2026-10-16 블록 링 계측).  2 MB 페이지면 블록이 흩어져도 명령 TLB 칸이 적게 든다.  어차피 다 차는 링이라
     *   상주 메모리를 앞당길 뿐이다.  커널이 못 하면(THP 꺼짐 · 5.14 미만) 그대로 — 예전 동작. */
    {   int hp_ = madvise(at, (size_t)g_jit_ring_bytes, MADV_HUGEPAGE);
        int pp_ = madvise(at, (size_t)g_jit_ring_bytes, 23 /* MADV_POPULATE_WRITE */);
        serial_printf("[jit] §ring-populate: 2 MB 권고 %a · 미리 채움 %a\n", (UINT64)(UINTN)(hp_ ? "실패" : "됨"), (UINT64)(UINTN)(pp_ ? "실패" : "됨")); }
    g_jit_ring_qn = g_jit_ring_bytes / 64u;
    g_jit_ring_q = (jit_ring_rec_t *)calloc(g_jit_ring_qn, sizeof *g_jit_ring_q);
    if (!g_jit_ring_q) { jit_strict_die("§code-ring", "큐를 못 얻었다"); return FALSE; }
    jit_tab_populate(g_jit_ring_q, (size_t)g_jit_ring_qn * sizeof *g_jit_ring_q);   /* §tab-populate — 링과 같이 */
    g_jit_ring = at; g_jit_ring_tail = 0; g_jit_ring_qh = g_jit_ring_qc = 0;
    g_jit_ring_pub = at;
    {   const char *t_ = getenv("JIT_TRLSPLIT");   /* ★§trl-split — 트레일러를 평행 링으로 (코드 링의 뜨거운 밀도) · JIT_TRLSPLIT=0 이 대조군 */
        if (!(t_ && *t_ == '0')) {
            void *q_ = MAP_FAILED;   /* 코드 링 위 4 GB 안 — 스텁의 `fn + cyc_off` (UINT32) 가 닿게 · 빈자리를 64 MB 걸음으로 */
            for (UINT32 k_ = 3; k_ < 60u && q_ == MAP_FAILED; k_++) {
                UINT8 *want_ = at + (UINT64)k_ * (64u << 20);
                q_ = mmap(want_, (size_t)g_jit_ring_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
                if (q_ != MAP_FAILED && q_ != (void *)want_) { munmap(q_, (size_t)g_jit_ring_bytes); q_ = MAP_FAILED; } }
            if (q_ != MAP_FAILED) { (void)madvise(q_, (size_t)g_jit_ring_bytes, MADV_HUGEPAGE);
                g_trl_ring = (UINT8 *)q_; g_trl_on = TRUE; }
            serial_printf("[jit] §trl-split: %a\n", (UINT64)(UINTN)(g_trl_on ? "켬 — 트레일러는 평행 링 (코드 링은 코드만 · JIT_TRLSPLIT=0 이 대조군)" : "실패 — 자리를 못 얻었다 (트레일러는 코드 뒤)")); }
        else serial_print("[jit] §trl-split: 끔 (JIT_TRLSPLIT=0 — 트레일러가 코드 바로 뒤)\n"); }
    serial_printf("[jit] §code-ring: 블록 코드 링 %u MB @ %p (JIT_ARENA_RING_MB)\n", (UINT64)(g_jit_ring_bytes >> 20), at);
    return TRUE;
}
static void sg_kill_block(jit_block_t *b);
static void jit_wsite_free(jit_block_t *b);
static void jit_build_stub2(void);   /* §stub2 (jit_stub2.inc) */
/* 큐 머리의 블록을 죽인다 — 그 영역을 아직 그 블록이 쥐고 있을 때만 (축출·무효화로 이미 놓았으면 영역만 버린다).
 *   부르는 자리는 미스 경로(번역 직전)다: 도는 블록이 없다 — 충돌 축출이 아무 슬롯이나 죽이는 것과 같은 조건. */
static void jit_ring_pop(void)
{
    jit_ring_rec_t *q = &g_jit_ring_q[g_jit_ring_qh];
    jit_block_t *b = q->b;
    if (b && b->code_len && (UINT8 *)(void *)b->fn == g_jit_ring + q->off) {
        sg_kill_block(b);                         /* 들어오는 엣지를 스텁으로 · 장부 은퇴 · valid = 0 */
        jit_wsite_free(b);
        b->code_len = 0;
        g_jit_ring_kills++;
    }
    g_jit_ring_qh = (g_jit_ring_qh + 1u == g_jit_ring_qn) ? 0u : g_jit_ring_qh + 1u;
    g_jit_ring_qc--;
}
/* ★§ring-direct (DESIGN-JIT-EMIT-C §9) — 번역은 링 꼬리에 곧장 낸다: 시작에 최대 크기 (`max`) 의 자리를 비우고 (그 자리에서
 *   시작한 옛 블록을 죽인다) 끝에 실제 크기만 확정한다 (`jit_ring_commit`).  번역이 실패하면 확정하지 않는다 — 비운 자리는 다음
 *   번역이 쓴다.  «조금 일찍» 죽이는 몫은 링 128 MB 의 0.02 % 이고, 링은 어차피 가장 오래된 블록부터 죽인다.
 *   한 바퀴 끝에 못 들어가면 남은 끝을 비우고 0 으로. */
static UINT8 *jit_ring_reserve(UINT32 max)
{
    max = (max + 15u) & ~15u;
    if (g_jit_ring_tail + max > g_jit_ring_bytes) {
        while (g_jit_ring_qc && g_jit_ring_q[g_jit_ring_qh].off >= g_jit_ring_tail) jit_ring_pop();
        g_jit_ring_tail = 0; g_jit_ring_laps++;
    }
    const UINT32 lo = g_jit_ring_tail, hi = lo + max;
    while (g_jit_ring_qc) {
        const UINT32 o = g_jit_ring_q[g_jit_ring_qh].off;
        if (o < lo || o >= hi) break;             /* 앞 바퀴의 다음 블록이 이 자리 너머 (또는 이번 바퀴 = 뒤) */
        jit_ring_pop();
    }
    /* 이 자리 «안» 에서 시작한 블록은 다 죽였다.  바로 앞 블록이 이 자리로 뻗어 들어오는 일은 없다 — 앞 블록 = 이번 바퀴에
     *   방금 놓은 것이고, 앞 바퀴의 블록은 시작이 lo 이상이다 (시작이 lo 앞이면 이미 그 바퀴에서 죽였다). */
    return g_jit_ring + lo;
}
/* 비운 자리의 앞 `need` 바이트를 이 블록의 것으로 확정한다 (≤ 비운 크기). */
static void jit_ring_commit(UINT32 need, jit_block_t *owner)
{
    need = (need + 15u) & ~15u;
    if (g_jit_ring_qc == g_jit_ring_qn) jit_ring_pop();
    {   UINT32 t = g_jit_ring_qh + g_jit_ring_qc; if (t >= g_jit_ring_qn) t -= g_jit_ring_qn;
        g_jit_ring_q[t].b = owner; g_jit_ring_q[t].off = g_jit_ring_tail; g_jit_ring_qc++; }
    g_jit_ring_tail += need;
}

/* `jlink_arena_report` 의 정의는 `jit_link.inc` (이 파일 뒤에 include 된다).  selftest 셋은 정의 없는 선언만 남았다. */
static void jlink_selftest(void);
static void jlink_selftest_reg(void);
static void jlink_selftest_res(void);
static void jlink_arena_report(void);
static void jit_build_res_tail_stencils(void);     /* §res-tail-stencil — 잔류 꼬리 w×wr 10 벌 */
static void jit_build_res_slow_stubs(void);        /* §stub-page — x87 포인터 느린 스텁 16 벌 + 겹 스텁 (§call-stub) */
static void jit_build_flat_guards(void);           /* §guard-shared — 평탄 가드 판정 몸 (proc 뒤) */
static void jit_build_procs(void);                 /* §proc — DSL 겹(mem_get 72 벌) + 셸 2 벌 (docs/cpu/dsl/DESIGN-PROC.md) */
static UINT8 *g_jit_proc_shell[4];                 /* §proc — 셸 4 벌 (flags_live × §novar) — `JIT_SHELL_IX` */
static UINT8 *g_jit_op_proc[JIT_OPPROC_N];         /* §op-proc — 블록이 부르는 proc (DESIGN-PROC §16) — vcpu `op_proc[]` 로 */
typedef int (*jit_pbake_fn)(jit_emit_t *);
static jit_pbake_fn g_jit_op_proc_bake[JIT_OPPROC_N];   /* §stkproc — 스택 proc 이면 굽는 함수 (모드 워드마다 지연 굽기) */
/* ★§opcall — 블록의 proc `call rel32` 재배치 자리 (블록 몸 오프셋 · 표적).  배치가 머리 길이만큼 밀어 rel32 를 채운다. */
#define JIT_PRC_MAX 256u
typedef struct { UINT32 off; UINT8 *to; UINT32 k; } jit_prc_t;
/* ★§prc-k — 블록 트레일러 끝의 «proc 호출 자리 표»: 반환 주소(fn 기준) → k.  proc 안에서 난 bail 의 k 를 C 가 찾는다. */
typedef struct { UINT16 ret; UINT16 k; } jit_prcsite_t;
static jit_prc_t g_prc[JIT_PRC_MAX];
static UINT8 *g_jit_op_shell;                        /* §op-proc — proc 셸 (k · var 대피 · call r11 · 상태 ≥2 → bail) */
static UINT8 *g_jit_seg_proc[12];                   /* §desc-nocache — 세그먼트 번호 → [0..5] PM 판 seg_pm · [6..11] seg_v86 (굽기가 채운다) */
static void jit_build_op_procs(void);                /* §op-proc — `dsl_flow_emit.inc` 뒤에 정의 (far_pm) */
static UINT8 *g_jit_proc_shell_poison[4];          /* §novar 검증판 — novar 셸이 호출 뒤 R8~R10 을 독값으로 (검증 무장 시 표를 이쪽으로) */
static UINT8 *g_jit_x87_wb_stub;                   /* §x87m-res — 걸친 x87 저장 흘리기 스텁 (레시피 12 가 부른다) */
BOOLEAN g_jit_shell_poison;                        /* 검증 무장(test-mode·markverify) — run.c 가 세운다 */
static UINT8 *jit_proc_addr_mem_get(unsigned wi, unsigned seg, unsigned wr, unsigned pe);   /* §proc — 축 → 구워진 루틴 */
static UINT8 *jit_proc_addr_mem_put_front(unsigned wi, unsigned seg, unsigned rmw, unsigned pe);   /* §res-dup ④ */
static UINT8 *jit_proc_addr_mem_put_back(unsigned wi, unsigned seg, unsigned defer, unsigned pe);
static UINT8 *jit_proc_addr_mem_dev(unsigned wi, unsigned seg, unsigned wr, unsigned pe);   /* §mmio-first */
static UINT8 *jit_dev_thunk_get(unsigned wi, unsigned wr, unsigned dead);   /* §dev-direct 썽크 */
static UINT8 *jit_dev_thunk_put(unsigned wi, unsigned dead);
static void jit_insn_bound_compute(void);
static void jit_mem_b_init(void);                  /* §mem-b — 앞 구멍 판 (CPUID · 노브) */
static void jit_mem_b_head_measure(void);           /* §mem-b — B 머리 최악 길이 (§insn-bound 항) */           /* §insn-bound — 명령 번역 최대 길이 (카탈로그에서 유도) */
static int  g_store_native_knob;                   /* 콘솔 토글 (jit_store_native_set) */
static int  g_store_native_stat;                   /* JIT_STORE_NATIVE_STAT */
void        jit_store_native_refresh(void);

static void jit_fpe_install(void);
/* §trap-eip / §xcount — jit_ensure 는 아래 정의보다 앞서므로 전방 선언 (같은 TU). */
static BOOLEAN g_trap_eip_active;
extern UINT32  g_jit_glue_extra;

/* ══ ★§seg-bounds — 구간 캐시의 그물 둘 ══════════════════════════════════════════════════════════════════
 * ① C→JIT 진입마다 대조 (`jit_segfb_stale`) — 세그먼트를 쓰는 C 자리 중 재계산이 빠진 곳이 있으면 여기서 드러난다.
 *    로그를 남기고 고친다 (체인 안에서 빠지면 다음 C 진입까지 낡은 구간이 산다 — 그래서 «그물» 이지 정본이 아니다).
 * ② 부팅 자기 검사 — 구간 판정이 정본 `seg_access_vec` 과 같은가를 무작위 속성·한계·오프셋·폭으로 대조한다. */
static void jit_strict_die(const char *what, const char *detail);
static UINT64 g_segfb_stale;
static __attribute__((noinline)) void jit_segfb_stale_note(jit_cpu_t *c, unsigned mask)
{
    static const char *const nm[6] = { "ES", "CS", "SS", "DS", "FS", "GS" };
    UINT64 n = ++g_segfb_stale, p10 = 1;
    while (p10 < n) p10 *= 10;
    if (p10 == n)
        for (int s = 0; s < 6; s++)
            if (mask & (1u << s))
                serial_printf("[seg-bounds] ★구간 캐시가 낡았다 #%lu — %a (sel=%x attr=%x lim=%x) · 재계산이 빠진 쓰기 자리가 있다\n",
                              (unsigned long)n, nm[s], (UINT64)c->seg[s].selector, (UINT64)c->seg[s].attrib, (UINT64)c->seg[s].limit);
    jit_segfb_all(c);
}
static void jit_segfb_selftest(void)
{
    static jit_cpu_t t;
    static const UINT16 AR[] = { 0x93, 0x92, 0x91, 0x90, 0x97, 0x96, 0x95, 0x94, 0xF3, 0xF7, 0x9B, 0x9A, 0x99, 0x98, 0x9F, 0x13, 0x17, 0x00, 0x82, 0x89,
                                 0x493, 0x497, 0x49B, 0x4F7, 0x4F3, 0x413 };
    static const UINT32 LIM[] = { 0u, 1u, 3u, 0x7Fu, 0xFFFEu, 0xFFFFu, 0x10000u, 0x1FFFFu, 0xFFFFF000u, 0xFFFFFFFEu, 0xFFFFFFFFu };
    static const UINT32 W[] = { 1u, 2u, 4u, 6u, 8u, 10u, 16u };
    UINT64 x = 0x9E3779B97F4A7C15ull, bad = 0, tot = 0;
    if (!g_hw_ops) return;                               /* 정본이 D 비트 위치를 백엔드에서 읽는다 */
    for (unsigned it = 0; it < 200000u; it++) {
        t.cr0 = (it & 1u) ? 1u : 0u;                     /* §seg-real — 리얼(한계만)과 PE(구간) 둘 다 */
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        UINT16 ar  = (x & 7u) ? AR[(x >> 3) % (sizeof AR / sizeof AR[0])] : (UINT16)(x >> 8);
        UINT32 lim = (x & 0x300u) ? LIM[(x >> 11) % (sizeof LIM / sizeof LIM[0])] : (UINT32)(x >> 20);
        UINT32 w   = W[(x >> 40) % (sizeof W / sizeof W[0])];
        UINT32 off;
        switch ((x >> 44) & 7u) {
        case 0: off = lim + (UINT32)((x >> 48) & 7u) - 3u; break;
        case 1: off = lim - w + (UINT32)((x >> 48) & 3u); break;
        case 2: off = 0xFFFFu - (UINT32)((x >> 48) & 15u); break;
        case 3: off = 0xFFFFFFFFu - (UINT32)((x >> 48) & 15u); break;
        case 4: off = (UINT32)((x >> 48) & 15u); break;
        default: off = (UINT32)(x >> 24); break;
        }
        for (int wr = 0; wr < 2; wr++) {
            UINT64 lo, hi;
            t.seg[VM_SEG_DS].attrib = ar; t.seg[VM_SEG_DS].limit = lim;
            jit_seg_bounds(&t, VM_SEG_DS, (BOOLEAN)wr, &lo, &hi);
            BOOLEAN mine = (BOOLEAN)(lo <= (UINT64)off && (UINT64)off + (UINT64)(w - 1u) <= hi);
            BOOLEAN canon = (BOOLEAN)(seg_access_vec(&t, VM_SEG_DS, off, w, (BOOLEAN)wr) == 0u);
            tot++;
            if (mine != canon && bad++ < 8u)
                serial_printf("[seg-bounds] ★자기 검사 불일치: pe=%u ar=%x lim=%x off=%x w=%u %a — 구간 %a · 정본 %a\n",
                              (UINT64)t.cr0, (UINT64)ar, (UINT64)lim, (UINT64)off, (UINT64)w, wr ? "쓰기" : "읽기", mine ? "통과" : "거절", canon ? "통과" : "거절");
        }
    }
    if (bad) jit_strict_die("§seg-bounds", "구간 판정이 정본 seg_access_vec 과 다르다");
    JLOGF("[seg-bounds] 자기 검사 %lu 판 — 정본과 같다\n", (unsigned long)tot);
}

void jit_ensure(void)
{
    if (!g_jit_env_inited) {
        g_jit_env_inited = TRUE;
        hyb_meter_init();                        /* §hyb-meter — 스텁·썽크 굽기 «전» (계측 판은 장치 직행을 안 굽는다 · jit_dev_direct_ok) */
        jit_simd_init();                         /* §xmm-r0 호스트 MXCSR · §simd-meter (SIMD_METER=1 이면 스텁 표를 계수 트램폴린으로) */
        jit_no_undef_refresh();                  /* §no-undef — `JIT_NO_UNDEFINED` 를 읽어 문맥 비트를 세운다 */
        jit_fpe_install();                       /* §x87-silicon-trap — SIGFPE = VM exit + #MF */
        /* ★★한 번짜리 초기화(스텐실·proc 굽기)는 «호스트 일» 이라 게스트의 첫 명령 «전» 에 돈다 —
         *   `vmm_main` 이 `vcpu_session` 직전에 한 번 부른다.  여기(`jit_run`)의 호출은 멱등한 뒷받침일 뿐이다.
         *   게스트가 도는 중(IF=0 아래)에 돌면 그동안 PIT 틱이 IRR 에 래치돼 첫 `sti` 가 스퍼리어스로 간다 (tcpuirqp). */
        /* JIT_DUMP=<gpa>: 그 gpa 에서 시작하는 블록이 설치될 때마다 호스트 코드를 16진으로
         * 찍는다 (`ndisasm -b64` 로 읽는다).  «JIT 이 이 블록을 무엇으로 컴파일했나» 를 보는 유일한 창.
         * ★설치 순간의 바이트다 — 그 뒤 체인 엣지 링크가 덧쓰는 자리는 안 보인다. */
        { const char *dv = getenv("JIT_DUMP");
          if (dv && *dv) g_jit_dump_gpa = (UINT32)strtoul(dv, NULL, 0);
          /* JIT_DUMP_PGOFF=<페이지 안 오프셋> — gpa 가 판마다 바뀌는 블록 (같은 코드가 다른 물리 페이지에 다시 실림): 그 오프셋에서
           *   시작하는 블록 처음 8 개를 찍는다 */
          const char *dp = getenv("JIT_DUMP_PGOFF");
          if (dp && *dp) g_jit_dump_pgoff = (UINT32)strtoul(dp, NULL, 0) | 0x80000000u;
          const char *dm = getenv("JIT_DUMP_MIN");             /* 〃 — gpa 하한 (부팅 중 같은 오프셋 블록이 8 칸을 먹지 않게) */
          if (dm && *dm) g_jit_dump_min = (UINT32)strtoul(dm, NULL, 0); }
        jit_stats_parse();                       /* §jit-stats — 대상별 켜기·주기 */
        jit_segfb_selftest();                    /* §seg-bounds — 구간 판정 = 정본 */
        if (g_jst_periodic) timer_register_bsp(jit_stats_timer, NULL, 1000000ull);   /* §jit-stats-timer — 1 s 눈금 */
        { const char *sa_ = getenv("JIT_SMC_AUDIT");        /* §smc-guard — 코드 페이지 보호 모델 (유일한 SMC 모델) · 노브는 감사만 */
          g_sg_on = 12 | ((sa_ && *sa_ && *sa_ != '0') ? 2 : 0);
          serial_printf("[smc-guard] 코드 페이지 보호 모델%s\n", (g_sg_on & 2) ? " · 감사(JIT_SMC_AUDIT) — 1 초마다 장부 대조 · 진입 검사 · 계수 보고" : "");
          if (g_sg_on & 2) timer_register_bsp(sg_audit_fire, NULL, 1000000ull); }
        /* 검증 모드는 src_hash 가 있어야 하므로 해시 계산을 강제로 켠다. */
        /* 종류별로 나누려면 미스 분류가 있어야 한다 — srchash 를 같이 켠다. */
        g_jit_srchash = (BOOLEAN)(g_jit_stats || g_xlt_on);
        /* Bisection: JIT_BUDGET=N runs N guest instructions on the JIT
         * then switches permanently to the hypervisor (the chk-cmd jit-budget path,
         * headless).  Block size is capped to the remaining budget so the switch lands
         * on the exact Nth instruction — binary-search N to localize a corrupting op. */
        { const char *bg = getenv("JIT_BUDGET");
          if (bg) jit_set_budget((UINT64)strtoull(bg, NULL, 0)); }   /* 첫 CPU = JIT_ONLY 는 vcpu_cpu_select 가 정한다 */
        /* §xcount — 정확 계수 브릿지: 좌표 노브가 하나라도 있으면 무장 (예산은 자기 arm 에서). */
        { extern void jit_xcount_arm(UINT64);
          const char *gc = getenv("JIT_GCOUNT");
          if (!g_xcount_on && gc && *gc && *gc != '0') {
              jit_xcount_arm(0);
              serial_printf("[xcount] exact guest instruction count ON — bridge at every instruction (+192 B glue)\n"); } }

        /* TRAP= 에 gcount 목표(icount·흡수된 bisect)가 있으면 스케줄러를 첫(min) 목표로 무장
         * (DESIGN-TRAP §5).  jit_xcount_arm(N)=base=N → budget=0 에서 run.c jit_budget_hit 가
         * 발화·다음 갭 재장전.  ★가드 없음: 자유계수 노브(JIT_GCOUNT)가
         * 먼저 XCOUNT_BIG 로 무장했어도 여기서 트랩 목표로 «덮는다» — 안 그러면 budget=0 이
         * 트랩 목표에서 안 나 icount 유실(공존 버그).  config 시점(gcount=0)이라 재무장 정확;
         * 자유계수는 경계에서 jit_gcount() 를 읽어 판정하므로 base 가 바뀌어도 무사. */
        if (trap_gcount_armed()) {
            extern void jit_xcount_arm(UINT64);
            UINT64 first = trap_gcount_first();
            jit_xcount_arm(first);
            serial_printf("[trap] gcount 스케줄러 무장: 첫 목표=%lu\n", (UINT64)first);
        }

        /* JIT_RECORD=<파일> / JIT_REPLAY=<파일> — 비결정 입력(IRQ·ISA DMA·읽기값)의
         * 기록/재생 (guest/debug/jitrr.h).  둘 다 정확 계수가 필요하고, 재생은 첫 사건부터 겨눈다
         * — 예산 스케줄러가 트랩 큐와 재생 큐의 min 을 본다 (run.c §sched). */
        { extern BOOLEAN jrr_init_from_env(void); extern void jit_sched_arm(void);
          if (jrr_init_from_env()) jit_sched_arm(); }

        /* eip(ip 트랩) 활성화: 번역시점 브릿지를 per-명령 검사·방출한다 (DESIGN-TRAP §5).
         * 브릿지가 명령마다 ≤ ~70 B 늘 수 있으니 §insn-bound 풀에 glue 여유를 준다. */
        if (trap_eip_any()) {
            g_trap_eip_active = TRUE;
            if (g_jit_glue_extra < 192u) g_jit_glue_extra = 192u;
            serial_printf("[trap] eip 브릿지 활성 (번역시점 cs:ip 매칭)\n");
        }
        /* Exit-cost counters (tools/perf_counter.*).  The counters and their
         * report have always existed but nothing ever set perf_enabled, so the
         * report was unreachable — which is why "the guest is slow on the VM
         * path" could only ever be argued, not measured.  New knob; no existing
         * behaviour changes when it is off. */
        { const char *pc = getenv("KVM_PERF");
          if (pc && atoi(pc)) { extern int perf_enabled; perf_enabled = 1;
              serial_printf("[perf] exit counters on — [PERF:auto] every %d exits\n",
                            (UINT64)PERF_DUMP_EVERY); } }
        /* Cache/arena sizing knobs (measure the working set, then size to it). */
        { const char *cb = getenv("JIT_CACHE_BITS");
          if (cb) { int b = atoi(cb); if (b >= 8 && b <= 24) {
              g_jit_cache_n = 1u << b; g_jit_cache_mask = g_jit_cache_n - 1u; g_jit_set_mask = g_jit_cache_mask & ~1u; } } }
        { const char *am = getenv("JIT_ARENA_MB");
          if (am) { int m = atoi(am); if (m >= 1 && m <= 2048) g_jit_chunk_bytes = (UINT32)m * 1024u * 1024u; } }
        { const char *ac = getenv("JIT_ARENA_CAP_MB");
          if (ac) { int m = atoi(ac); if (m >= 1 && m <= 2048) g_jit_arena_cap = (UINT32)m * 1024u * 1024u; } }   /* ≤ 2 GB — §arena-va (rel32 가 아레나 전체에 닿아야) */
        if (g_jit_arena_cap < g_jit_chunk_bytes) g_jit_arena_cap = g_jit_chunk_bytes;  /* ≥ one chunk */
        { const char *rm = getenv("JIT_ARENA_RING_MB");                       /* §code-ring — 0 = 크기 클래스 빈 */
          if (rm) { int m = atoi(rm); if (m >= 0 && m <= 1024) g_jit_ring_bytes = (UINT32)m * 1024u * 1024u; } }
    }
    if (!g_jit_on) return;
    if (g_jit_chunks && g_jit_cache) return;
    if (!g_jit_chunks) {
        if (!jit_new_chunk()) { g_jit_on = FALSE; return; }   /* first chunk        */
        if (!jit_ring_init()) { g_jit_on = FALSE; return; }   /* §code-ring        */
    }
    if (!g_jit_cache) {
        /* ★§abs32 (DESIGN-CHAIN §8) — 블록 표는 아래 2 GB 에 (`MAP_32BIT`, 0 으로 채워진 페이지): 드라이버의 조회가 `[abs32 + slot*80]`
         *   로 짚는다.  못 얻으면 calloc — 그러면 `jit_abs32_check` 가 «닿지 않는다» 를 찍고 드라이버 축이 안 열린다. */
        UINTN bytes = (UINTN)g_jit_cache_n * sizeof(jit_block_t);
        {   /* §tab-huge — 블록 표를 예약 큰 페이지 풀 (vm.nr_hugepages · 어플라이언스는 커널 cmdline `hugepages=`) 에 (기본 켬 ·
             *   JIT_TAB_HUGE=0 끔).  해시로 흩어 읽는 64 MB 표의 TLB 미스: Win98 스크롤 페이서 속도 +4–6 % · 탕감 −6~11 %
             *   (2026-11-09 A/B, 44be5a31).  풀이 없거나 모자라면 mmap 이 그 자리에서 실패하고 (개인 매핑 — 커널이 mmap 때
             *   예약한다, 나중 SIGBUS 없음) 아래 4 KB 경로 그대로.  THP 는 쓰지 않는다: 풀을 안 쓰고 조각난 메모리에선 일부만
             *   붙으며 (실측 80 MB 중 8 MB · 효과 없음) 기동 때 압축 정지 · khugepaged 배경 일만 남는다 (어플라이언스 커널엔 THP 가
             *   아예 없다).  아래 2 GB (MAP_32BIT) 는 그대로 — §abs32. */
            const char *th = getenv("JIT_TAB_HUGE");
            if (!(th && *th == '0')) {
                const UINTN hp = 2u << 20, len = (bytes + hp - 1u) & ~(hp - 1u);
                /* ★MAP_32BIT 는 hugetlb 에서 무시될 수 있다 — 어플라이언스 6.12 커널에서 0x7f9f… 에 잡혀 §abs32 가 깨졌다 (드라이버 OFF ·
                 *   2026-11-09 qrun).  그래서 아래 2 GB 의 2 MB 정렬 자리를 차례로 «덮지 않는 고정» 으로 짚고, 끝이 2 GB 안인지 본다. */
                void *hraw = MAP_FAILED; int why = 0;   /* 1 = 풀 없음/모자람 · 2 = 아래 2 GB 에 자리 없음 */
                for (UINTN base = 0x40000000u; base + len <= 0x80000000u; base += 64u << 20) {
                    void *r_ = mmap((void *)base, len, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | MAP_FIXED_NOREPLACE, -1, 0);
                    if (r_ == MAP_FAILED) { if (errno == ENOMEM) { why = 1; break; } continue; }   /* EEXIST — 다음 자리 */
                    if ((UINTN)r_ != base || (UINTN)r_ + len > 0x80000000u) { munmap(r_, len); continue; }   /* NOREPLACE 를 모르는 커널 */
                    hraw = r_; break;
                }
                if (hraw == MAP_FAILED && !why) why = 2;
                if (hraw != MAP_FAILED) {
                    g_jit_cache = (jit_block_t *)hraw;
                    serial_printf("[jit] §tab-huge: 블록 표 %p %lu MB · 큰 페이지 (예약 풀)\n", hraw, (UINT64)(len >> 20));
                } else
                    serial_printf("[jit] §tab-huge: %a — 블록 표는 4 KB 페이지\n", why == 1 ? "큰 페이지 풀 없음/모자람" : "아래 2 GB 에 자리 없음");
            }
        }
        if (!g_jit_cache) g_jit_cache = (jit_block_t *)(UINTN)pmm_alloc_pages_low((bytes + 4095u) / 4096u);
        if (!g_jit_cache) g_jit_cache = (jit_block_t *)calloc(g_jit_cache_n, sizeof(jit_block_t));
        if (!g_jit_cache) { g_jit_on = FALSE; return; }
        jit_tab_populate(g_jit_cache, bytes);
        {   /* §tab-huge — 실제로 큰 페이지가 붙었나 (smaps 의 AnonHugePages) */
            FILE *sm = fopen("/proc/self/smaps", "r"); char ln[256]; int in_ = 0;
            while (sm && fgets(ln, sizeof ln, sm)) {
                unsigned long lo, hi;
                if (sscanf(ln, "%lx-%lx ", &lo, &hi) == 2) in_ = (UINTN)g_jit_cache >= lo && (UINTN)g_jit_cache < hi;
                else if (in_ && (!strncmp(ln, "Private_Hugetlb:", 16) || !strncmp(ln, "KernelPageSize:", 15)))
                    serial_printf("[jit] 블록 표 %s", ln);
            }
            if (sm) fclose(sm);
        }
        g_jit_set_next = (UINT8 *)calloc(g_jit_cache_n / 2u, 1u);
        if (!g_jit_set_next) { g_jit_on = FALSE; return; }
    }
    jit_stats_parse();   /* §mem-stat = JIT_STATS=mem — 꼬리(옛·잔류)를 굽기 «전» 에 정한다 (첫 판이 잔류 꼬리 앞에만 읽어 비잔류 분모가 0 이었다) */
    jit_mem_b_init();                  /* §mem-b — 앞 구멍 A/B 판 (꼬리 굽기 «전») */
    jit_build_res_tail_stencils();     /* §res-tail-stencil — 잔류 꼬리 10 벌 (w × wr) */
    g_je_exit_rsp_disp = JIT_EXIT_RSP_DISP;   /* §exit-rsp — 공용 기계의 출구는 RSP 를 칸에서 (어느 깊이에서든 나간다) */
    jit_build_res_slow_stubs();        /* §stub-page — x87 포인터 스텁 16 벌 + 겹 스텁 (RWX 페이지, 예약 안 proc 영역 뒤 — §stub-near) */
    jit_build_procs();                 /* §proc — DSL 겹 + 셸 */
    jit_build_flat_guards();           /* §guard-shared — 평탄 가드 판정 몸 (proc 뒤에 잇는다) */
    jit_build_stub2();                 /* §stub2 — 창 (링 0 VM) 일 때 (장치 썽크·proc «뒤» — 비창 스텁이 썽크 주소를 굽는다) */
    g_je_exit_rsp_disp = 0;
    jlink_arena_report();              /* ★다 싣고 «난 뒤» */
    jit_mem_b_head_measure();          /* §mem-b — B 머리 길이 (상한의 항) */
    {   const char *kr = getenv("JIT_RAS");          /* ★§ras — 창 판만 (§gl 이 서야 뜻이 있다 · 못 서면 §link 축이 끈다) */
        g_ras_on = (BOOLEAN)(g_win_on && !(kr && *kr == '0'));
        if (g_ras_on) g_jit_glue_extra += 48u; }     /* §insn-bound — CALL 뒤 ras_push 37 B */
    jit_insn_bound_compute();          /* §insn-bound — 명령 번역 상한 (카탈로그에서 유도) */
    g_store_native_knob = 1;           /* 디버그 기록기(wwatch·bp·vgatrace)가 무장되면 refresh 가 끈다 */
    jit_store_native_refresh();
    jit_load_native_refresh();         /* §load-native — 읽기 워치 상태로 res-tail(§rdoff) 확정 */
    timer_register_bsp(cpw_epoch_fire, NULL, CPW_EPOCH_US);   /* §page-exec — 도장의 세대 (§smc-guard §6) */
    serial_printf("[exact-inval] 원본 바이트 비교 (쓰기 경로 비용 0, K 한계 없음)\n");
    JLOGF("[jit] on: chunk=%d MB cap=%d MB, cache=%d entries\n",
                  (UINT64)(g_jit_chunk_bytes >> 20), (UINT64)(g_jit_arena_cap >> 20),
                  (UINT64)g_jit_cache_n);
    jit_abs32_check();                 /* §abs32 (DESIGN-CHAIN §8) — 낸 코드가 abs32 로 짚을 것들이 아래 2 GB 에 있나 */
    jit_build_ibridge();               /* §ibridge — 명령 경계 브릿지 스텁 7 벌 (노브가 켜진 판만 부른다) */
    blkring_init_env(); jit_build_blkring_stub();   /* §blkring-stub — JIT_BLKRING=1 이면 스텁을 굽는다 */
    jit_jprof_init();                               /* JIT_PROF=<초> — 블록 머리 + 표본 스레드 */
    jit_flat_attr_init();              /* §flat-guard — 속성 표 */
    jem_gen_mat_init();                /* gen 꼴의 정적 재료 — 바이트 · r11 꼴 */
    jf_mat_rm_init();                  /* 손 꼴 `op reg, [rsi]` 의 정적 재료 */
    jf_mat_mi_init();                  /* 손 꼴 `op [rsi], imm` 의 정적 틀 */
    jit_link_axis_init();              /* §link — 드라이버 축: 노브·디버그 축·abs32 로 정하고, 열리면 굽는다 */
}

/* RIP advance for a whole block (mirrors advance_rip; mode bit0 = 16/32 wrap).
 * The block is physically contiguous and non-branching, so advancing by the
 * summed instruction length is bit-identical to advancing per instruction. */
/* ★«절대» 다 (진입 rip 은 블록 키의 항 — DESIGN-CHAIN §2-b): 진입 rip 은 블록의 사실(`b->rip`)이지 `c->rip` 의 현재값이 아니다.  블록 안에서
 *   `c->rip` 을 건드린 것(INOUT 스텁의 «올렸다 되돌리기» · 겹의 rip0 되돌리기)이 있어도 여기서 그 값을 안 믿는다.
 *   16 비트 CS 의 상위 16 은 옛 가산과 같이 보존한다 (진입 때 `c->rip & 0xFFFF == b->rip` 이라 값이 같다). */
static void jit_advance_rip(jit_cpu_t *c, const jit_block_t *b, UINT32 nbytes, UINT8 mode)
{
    if (mode & 1u) c->rip = (b->rip + nbytes) & 0xFFFFFFFFu;
    else           c->rip = (c->rip & ~0xFFFFull) | ((b->rip + nbytes) & 0xFFFFu);
}

#include "jit_regdisp.inc"

/* ★R2b — 링커의 «타입» 이 여기서부터 필요하다: 부팅에 굽는 넷(TLB 꼬리·느린 읽기·
 * 저장 꼬리·느린 쓰기)이 통합 조각으로 산다.  해결자(`jit_link_host.inc`)는 여전히
 * 아래에 있다 — 그건 `jit_acc_ctx_t`·접근 기구를 쓰므로 이 자리에 못 온다. */
/* ── ★★§strict — 「조각이 없으면 찾다가 죽는다」 (2026-09-17, 사용자 결정) ────────────────
 *
 * 폴백이 없는 지금, 스텐실·proc 이 없거나 못 놓으면 그 명령은 조용히 «갭» 이 되어 VM 이
 * 실행한다 — 계수기 한 줄이 로그에 묻힐 뿐 부팅은 초록이다.  ∴ 계수가 아니라 **즉시 정지**한다 — 번들을
 * 뜨고 얼린다 (`debug_freeze_request`).  «블록이 찼다»(`e->overflow` → `JEND_ARENA`)만 정지가 아니다.
 * ★프로덕션 빌드(DEBUG_FREEZE=0)에서는 로그만 남기고 VM 폴백으로 간다. */
static void jit_strict_die(const char *what, const char *detail)
{
    serial_printf("[jit] ★★§strict: %a — %a.  조각 없이는 안 간다: 얼린다.\n",
                  (UINT64)(UINTN)what, (UINT64)(UINTN)(detail ? detail : "-"));
#if DEBUG_MODE >= 1 && DEBUG_FREEZE
    { void debug_freeze_request(const char *, BOOLEAN);
      debug_freeze_request("jit-strict: fragment missing/rejected", TRUE); }
#endif
}
/* §stkproc — 스택 proc 의 지연 굽기 (정의는 자리 레인 proc 굽기 뒤).  링크가 블록의 모드 워드로 창 판 proc 을 고른다. */
static UINT8 *jit_stkproc_get(unsigned ix, UINT8 mode);
static UINT8 *jit_stkproc_get_t(unsigned ix, UINT8 mode, int term, BOOLEAN *tstore);   /* §term-smc */
static UINT8 *jit_stkproc_target(unsigned ix, UINT8 mode);   /* §stkproc — 지금 번역하는 블록이 부를 판 (창 블록 = 창 판 · 아니면 비창 판) */
static UINT8 jit_xlate_mode_now(void);
static int jit_proc_stk(jit_emit_t *e, UINT8 recipe, UINT8 w, UINT8 hr);
static void jit_stkproc_invalidate(void);   /* §opproc — 실행 중 바뀌는 노브가 낼 코드를 바꾸면 지연 굽기 proc 캐시를 비운다 */
static int jit_proc_spadd(jit_emit_t *e, UINT8 w);
static BOOLEAN g_pbake_spundo;                         /* §opproc — 굽는 proc 이 §sp-undo 기록(레시피 6)을 냈다 → 성공 끝에서 지운다 */
static void jit_proc_spundo_end(jit_emit_t *e);
/* §opproc — 레지스터 열쇠의 재료 `op [rsi], r` : 게스트 레지스터 번호 → 집 (w≥2: 0~3 = RAX~RBX · 4~7 = R12~R15 ·
 *   w=1: 0~7 = AL~BH «REX 없이»). */
static void jit_proc_alu_m0r(jit_emit_t *e, UINT8 idx, UINT8 w, UINT8 reg)
{
    if (w != 1u) { je_alu_m0r(e, idx, w, (UINT8)(reg < 4u ? reg : reg + 8u)); return; }
    if (reg < 4u) { je_alu_m0r(e, idx, 1u, reg); return; }
    je_m0_begin(e, 1u, (UINT8)(idx == 7u ? JE_WFA_RD : JE_WFA_RD | JE_WFA_WR), reg, JR_NONE);   /* AH~BH — REX 없음 */
    je_u8(e, (UINT8)(idx * 8u)); je_modrm_m0r(e, reg); je_m0_end(e);
}
static int jit_proc_call_static(jit_emit_t *e, UINT32 ix);
#include "jit_link.inc"
static int jit_proc_acc(jit_emit_t *e, UINT8 recipe, const jlink_acc_t *a, UINT32 seg);   /* §opproc — proc 판의 접근 구멍 */
static void jit_proc_acc_defer(const jlink_acc_t *a, UINT8 recipe, UINT32 seg);            /* §opproc — 재료가 뒤따르는 구멍 */
static void jit_proc_mat_begin(jit_emit_t *e);
static int  jit_proc_mat_end(jit_emit_t *e, UINT8 fl);
static BOOLEAN jit_proc_land_settle(jit_emit_t *e, unsigned isl0);
static void jit_proc_plan_head(void);
static int jit_proc_end(jit_emit_t *e, UINT8 fl, BOOLEAN smc);
/* ★시그니처 어휘 (C1) — DSL «입력 선언» 이 쓰는 번호.  소유자는
 *   `dsl/types.dsl`+`dsl/prelude.dsl` 하나뿐이다 (build/dsl_sigvocab.inc). */
#include "dsl_sigvocab.inc"

/* §near-branch-rip — 근거리 분기가 계산한 타겟을 c->rip 에 커밋한다.
 *
 * SDM 은 근거리 JMP/Jcc/CALL/RET/LOOP 에서 폭을 **유효 오퍼랜드 크기**로 정하고
 * (CS.D 는 그 기본값일 뿐이며 0x66 이 뒤집는다), 16비트면
 *     tempEIP <- … ;  EIP <- tempEIP AND 0000FFFFH
 * 즉 상위 16비트를 **지운다**.  그래서 rw==2 여도 저장은 32비트로 하고 그 전에
 * zero-extend 한다 — 16비트 스토어(`mov [rip],ax`)는 슬롯의 상위를 보존하므로
 * 남아 있던 값이 EIP 로 새어 나간다.
 *
 * 그 «새어 나감» 이 실제로 게스트를 죽인 적이 있다: `920998e5` 의 DIBENG 결함은
 * 16비트 로드가 남긴 RAX 상위가 EIP 로 들어가 EIP=0xffff2a7d 가 된 것이었다.
 * 여기(rel 계열)는 16비트 덧셈이 저절로 랩해서 하위는 늘 맞았지만 상위를
 * 보존하는 성질은 같다 — 불변식 하나에 기대는 대신 규칙대로 지운다. */

/* Materialize live host arithmetic flags into c->rflags before a helper CALL
 * (the call clobbers host flags) or at a block boundary.  No-op if none live.
 * Uses RAX/RCX — callers must not have a needed value in those at this point
 * (the memory-write path keeps its value in RDX, untouched here). */
/* ── jitstatics — 블록을 짜는 «정적 상태» (M2 1단) ─────────────────────────
 * 번역 중 「호스트가 게스트 상태를 들고 있다」를 한 곳에 모은다.
 *
 * ★지금까지 이런 잔류가 **둘** 있었고 각자 따로 관리됐다 (제안서 §6: 「명령 경계를
 * 넘는 잔류가 **이미 둘** 있다 — `flags_live`, x87 FP-run」).  그 둘을 여기 합친다.
 *
 * ★고쳐지는 것은 «롤백» 이다.  부분 emit 되돌리기가 필드를 **손으로 나열**하던
 * 자리가 넷이었고(save 1 + restore 3), 셋째 잔류(GPR — 레지스터 파일 왕복, 블록 비용의 ≈40%)를
 * 더하려면 그 넷을 다 찾아야 했다 — §1 이 말하는 배치 그대로다.  이제 구조체
 * 대입 하나이고, 필드를 더해도 롤백은 안 건드린다.
 *
 * ★파라미터 목록은 «아직» 안 넓힌다.  `UINT8 *flags_live` 를 받는 함수가 16 개인데,
 * 지금 넓히면 기능 변화 0 인 155 곳 변경이다.  GPR 잔류가 실제로 그 함수들에
 * 닿아야 할 때 «이유가 생겨서» 넓히는 편이 낫다 — 그때는 게이트도 같이 온다. */
/* (`jit_statics_t` 는 한 명령의 번역 상태 `jit_xstate_t` 옆 — 위) */

/* ★§x87-silicon-trap — 번역 중 모으는 fp-site.  블록 끝에서 코드 뒤에 붙는다.
 *   ★넘치면 그 명령은 **못 낸다**(방출기가 0 → 블록 끝) — 표에 없는 자리에서 트랩이 나면
 *     핸들러가 rip 을 못 되돌리므로, 그 실패는 보이는 쪽으로 낸다. */
#define JIT_FPS_MAX 32u
#define JIT_STS_MAX 256u   /* §stub2 — 블록 하나의 스텁 자리 상한 (넘으면 §strict — 설계 밖) */
static jit_fpsite_t g_fps[JIT_FPS_MAX];
/* §x87-land — 지금 낸 x87 창 자리의 착지 인자 (`jit_emit_x87_ptr` 가 세우고 fp-site 를 적는 놓기가 그 줄에 싣는다 — 늘 비운다) */
static struct { BOOLEAN on; UINT32 site; UINT64 p; UINT16 len; UINT8 wf; } g_x87w;
/* ★§imm-patch — 번역 중 모으는 즉치 자리 (jit_immpatch.inc).  fps 표와 같은 규약으로 블록 뒤에 붙는다.
 *   ★넘치면 그 «명령» 의 자리를 버린다 (표에 없는 필드는 «덮이지 않은» 것이라 그 즉치가 바뀌면 재번역 —
 *     느려질 뿐 틀리지 않는다). */
#define JIT_IMP_MAX 96u   /* §disp-patch — 블록마다 실제 개수만 저장 (b->nimp) · 이건 번역 중 표의 상한 (4 KB 블록의 변위 ~55) */
static jit_impsite_t g_imp[JIT_IMP_MAX];
/* ★번역 중의 cum[] (cum[i] = 명령 0..i-1 의 게스트 바이트).  블록 구조체에서 나왔다 (2026-09-17, 명령 캡
 *   삭제) — 번역이 끝나면 코드 트레일러로 복사되고(`jit_block_cum`) 실행 경로는 거기서 읽는다.  번역은
 *   단일 실행이라 정적 하나면 된다 (`g_fps` 와 같은 규약). */
static UINT16 g_xlate_cum[JIT_MAX_INSN + 1u];
/* ★(DESIGN-CHAIN §2-b) 번역 중인 블록의 «진입 rip» (CS.D 마스크).  배치가 rip 즉치 셋(다음 명령·분기 목표·이 명령)을
 *   여기 + `g_xlate_cum[k]` 로 만든다 (`jit_fast`).  `b->rip` 과 같은 값 — b 는 번역이 끝난 뒤에야 채워진다. */
static UINT32 g_xlate_rip;
static UINT32 g_jit_ninsn_max;            /* §no-cap 계측 — 실제로 생긴 최장 블록 (명령 수) */
static UINT64 g_jit_blocks_over64;        /* 옛 캡(64)을 넘긴 블록 수 */
/* ★★맨 코드-클래스는 «블록 아레나 영역» 의 상한이고, 영역엔 코드(≤8192) 뒤에 원본
 *   트레일러(≤ JIT_MAX_INSN*15)와 fps 표(≤ JIT_FPS_MAX*sizeof)가 붙는다.  셋의 합이
 *   맨 클래스를 넘으면 `jit_run_one` 의 memcpy 셋이 옆 영역을 넘겨 쓴다 (2026-09-15
 *   Win95 크래시).  이 캡·트레일러 상수를 누가 키우면 여기서 **빌드가 선다**. */
_Static_assert(19456u >= JIT_PRO_MAX + JIT_BLOCK_CODE_MAX + (UINT32)(JIT_MAX_LINES * 128u)
                        + (UINT32)((JIT_MAX_INSN + 1u) * sizeof(UINT16)) * 2u   /* cum + §pacer 출구 사이클 */
                        + (UINT32)(JIT_FPS_MAX * sizeof(jit_fpsite_t)) + (UINT32)(JIT_IMP_MAX * sizeof(jit_impsite_t))
                        + (UINT32)sizeof(jit_link_t) + 4u + JIT_STS_MAX * 10u + 4u + JIT_PRC_MAX * (UINT32)sizeof(jit_prcsite_t),
               "맨 코드-클래스(19456)가 머리+코드+원본트레일러+cum+출구 사이클+fps 표+즉치 자리표+링크 트레일러의 최대를 못 담는다 "
               "— g_jit_class_bytes 의 맨 값을 키워라");

/* EA HEAD of the inlined lmem_get §fast path (softmmu inline): emit the
 * native effective-address arithmetic into RDX = linear address.  This is the
 * operand-shape-DEPENDENT part (base/index/scale/disp/addr-size/seg) — it varies
 * per memory operand and so stays a live emit (the fixed TLB-check tail that
 * follows is copy-and-patched, see jit_emit_load_tail).  Returns 0 on success,
 * -1 if this addressing/width isn't inlined (caller emits the pure CALL).  Uses
 * RDX/RSI only (preserves the RAX/RCX operand regs); the caller has flushed flags
 * and the EA arithmetic clobbers host flags. */
/* §seg-gate — 번역 시점의 dc_mode.  EA 헤드가 «이 블록이 PM 인가» 를 알아야 하는데
 * b->mode 는 jit_translate 가 **끝난 뒤에** 대입된다(jit_run_one).  모드는 블록 키의
 * 일부라 한 블록은 한 모드에서만 도니, 번역 구간에 유효한 이 값으로 충분하다.
 * (번역은 g_jit_vcpu / `jit_vcpu_t.cur` 와 같은 단일 실행 가정 위에 있다.) */
static UINT8 g_xlate_mode;
/* ★§xc — 번역 문맥 표: 메모리 접근 레시피가 고를 길의 «블록 상수» 몫 (모드 · 노브 · 창).  `g_xlate_mode` 를 세우는 자리마다
 *   (`jit_xc_fill`) 다시 채운다 — 블록 번역 시작 · 중첩 굽기의 세움과 되돌림.  블록 도중에 바뀌는 것 (`g_land_far` · 착지 칸 ·
 *   `g_stub_spc_req`) 은 여기 없다 — 레시피가 접근마다 본다.  모드 비트를 바꾸는 명령은 블록을 끝내거나 (§flat-guard) 분류가
 *   바뀌면 나간다 — 표는 블록 안에서 늘 맞다. */
enum { XC_ST1 = 1u, XC_ST2 = 2u, XC_WIN = 4u, XC_BC = 8u };   /* 길 비트 — 블록 자리 스텁 · 스텁 · B 창 · B (읽기: 닫힘 · 쓰기: 열린 b_wr) */
typedef struct {
    UINT8 rd[6][5];     /* 읽기 길 비트 [세그][폭 1 · 2 · 4 · 6 · 8] */
    UINT8 wr[2][6][5];  /* 쓰기 길 비트 [RMW][세그][폭] */
    UINT8 gsh[6];       /* 세그 부류 — 0 FLAT · 1 Z0 · 2 ZD · 3 게이트 (ES · SS · DS 만 블록 부류를 따른다) */
    UINT8 dev[5];       /* 장치 우선 · 직행 [폭] */
    UINT8 flb[6];       /* 스텁 자리 fl 비트 (`jit_stub_flbits`) [세그] */
    UINT8 uhi[6];       /* §eu-axis — 부류 3 (일반) 세그를 «상한 하나 + base» 인라인 게이트로 낸다: V86 블록 = 여섯 다 · EU 블록 = ES · SS · DS */
    UINT8 zdw;          /* §zdw — ZD ∧ CPL3 ∧ PG 블록 (GS = ZD 창): 부류 2 (ZD) 세그의 인라인 하한 게이트를 안 낸다 · 자리 표 nw 비트 1 */
    UINT8 pe, cpl3, stkf, inl, sf2, nmb, v86;   /* v86 = V86 블록 (a16 바이트는 게이트 없이 base 만 — 한계가 늘 0xFFFF) · stkf = 스택 접근이 SP 폭 접기 (FLAT · Z0 아님) · inl = 인라인 스텁 (노브 · 창) ·
                                                   sf2 = 스택 접기 판 (B 1 · A 2) · nmb = B 판 아님 (`!g_mem_b`) */
} jit_xc_t;
static jit_xc_t g_xc;
static void jit_xc_fill(void);   /* 정의는 스텁 판 (jit_stub2.inc) 뒤 */

/* dst = lin, scr = one scratch.  §store-native 는 RDX 를 «값» 으로 쓰므로 EA 를
 * 다른 레지스터에 만들어야 한다 — 그래서 목적/스크래치를 매개변수로 뺐다.
 * 읽기 경로는 종전대로 (RDX, RSI) 로 부른다. */
#include "jit_immpatch.inc"   /* ★§imm-patch — 즉치 자리표: 놓기의 판정 + STALE 에서의 갱신 */

/* §smc-guard 3 단계 — 핸들러가 쓰기와 겹친 블록 하나를 처리한다.  TRUE = 즉치만 바뀌어 살렸다 · FALSE = 무효화했다.
 *   무효화 순서: 들어오는 엣지를 스텁으로 (`jit_block_unlink`) → 장부 은퇴 → `valid = 0`.  ★호스트 코드는 지금 풀지 않는다 —
 *   `code_len` 을 남겨 두면 그 슬롯이 미스 경로로 재사용될 때 회수된다 (도는 블록의 발밑이 사라지지 않는다).
 *   도는 블록이면 이탈은 느린 길의 `selfmod_note` 가 낸다 (마지막 저장 주소가 이 블록 바이트 안). */
static void sg_kill_block(jit_block_t *b);
extern BOOLEAN g_sg_bulk_note;
static BOOLEAN sg_enforce_block(jit_block_t *b, UINT32 i0, UINT32 i1)
{
    /* ★표적 판정 — 쓴 원본 첨자 [i0, i1] 만 원본 트레일러와 비교한다.  밖의 바이트는 트레일러와 같다: 코드 바이트를 덮는 쓰기는
     *   전부 핸들러를 거치고, 핸들러는 즉치를 고칠 때 트레일러도 고친다 (강제 모드의 불변식 — 검증 축의 진입 검사가 본다).
     *   `imp_try_patch` 는 원본 전체를 한 바이트씩 되읽었다 (Doom2 timedemo 에서 656 만 번 × 244 ns — 2026-10-01 실측). */
    if (b->src_len && i1 < b->src_len) {
        UINT8 *src = jit_block_trl(b);
        const jit_impsite_t *st = jit_block_imp(b);
        /* ★§straddle-tail — 꼬리 몫 바이트는 고치지 않는다.  꼬리를 지키는 것은 실행 직전의 꼬리 검사(번역 때 바이트를 상수로
         *   품는다)이고, `tail_pg` 는 번역 때의 프레임이다 — 게스트가 꼬리 페이지를 다시 매핑한 뒤 옛 프레임이 데이터로 쓰이면
         *   그 쓰기로 즉치를 고친 블록이 새 매핑의 꼬리와 같다는 검사를 통과해 데이터를 즉치로 돈다 (WinBench PT32 의
         *   `mov word [48d608], 0` → 0x0300).  꼬리 몫이 바뀌면 죽인다 — 다시 번역하면 지금 매핑의 꼬리를 읽는다. */
        const UINT32 head = b->straddle ? 0x1000u - (b->tag & 0xFFFu) : 0xFFFFFFFFu;
        {   /* ★§sg-memcmp (11-30) — 먼저 «같은가» 만 연속 구간 memcmp 로 (시작 페이지 몫 · 꼬리 몫 많아야 둘).  HV 구간의 더티 페이지
             *   알림 (§hyb-dirty) 은 페이지 통째라 그 페이지 블록마다 [0, 끝] 을 보고, 거의 늘 «같다» 로 끝난다 — 바이트마다
             *   `jit_block_src_gpa` 를 부르던 비교가 HV → JIT 전환 비용의 큰 몫이었다 (§5.18).  다르면 아래 바이트 길 그대로. */
            BOOLEAN same = TRUE;
            if (i0 < head) {
                const UINT32 e = i1 < head ? i1 : head - 1u, g = b->tag + i0;
                same = !__builtin_memcmp(&guest_pages[g >> 12][g & 0xFFFu], src + i0, e - i0 + 1u);
            }
            if (same && i1 >= head) {
                const UINT32 st0 = i0 > head ? i0 : head, g = jit_block_src_gpa(b, st0);
                same = !__builtin_memcmp(&guest_pages[g >> 12][g & 0xFFFu], src + st0, i1 - st0 + 1u);
            }
            if (same) return TRUE;
        }
        BOOLEAN diff = FALSE, inside = TRUE;
        for (UINT32 i = i0; i <= i1; i++) {
            UINT32 g = jit_block_src_gpa(b, i);
            if (guest_pages[g >> 12][g & 0xFFFu] == src[i]) continue;
            diff = TRUE;
            if (i >= head) { inside = FALSE; break; }
            UINT32 q;
            for (q = 0; q < b->nimp; q++) if (i >= st[q].src && i < (UINT32)st[q].src + st[q].width) break;
            if (q == b->nimp) { inside = FALSE; break; }
        }
        if (!diff) return TRUE;                       /* 같은 값 — 블록은 그대로다 */
        /* §disp-patch — 자리마다 «원본 바이트 → 꼴 → 호스트 바이트» (즉치 = RAW · 변위 = SX32/ZX32/SX8).  먼저 전부 담을 수
         *   있는지 본다 — SX8 (disp8 칸) 에 −128..127 밖의 값이 오면 이 블록은 그 인코딩으로는 못 고친다 → 아래에서 죽인다. */
        if (inside) {
            for (UINT32 q = 0; q < b->nimp && inside; q++) {
                if (st[q].kind == JIMP_K_RAW || st[q].src + (UINT32)st[q].width <= i0 || st[q].src > i1) continue;
                UINT32 raw = 0, v; UINT8 hw;
                for (UINT32 j = 0; j < st[q].width; j++) {
                    UINT32 g = jit_block_src_gpa(b, st[q].src + j);
                    raw |= (UINT32)guest_pages[g >> 12][g & 0xFFFu] << (8u * j);
                }
                if (!jimp_site_bytes(st[q].kind, st[q].width, raw, &v, &hw)) inside = FALSE;
            }
        }
        if (inside) {                  /* 자리 안만 바뀌었다 — 그 자리들만 고친다 */
            for (UINT32 q = 0; q < b->nimp; q++) {
                if (st[q].src + (UINT32)st[q].width <= i0 || st[q].src > i1) continue;
                UINT8 *at = (UINT8 *)(void *)b->fn + st[q].off;
                UINT32 raw = 0;
                for (UINT32 j = 0; j < st[q].width; j++) {
                    UINT32 g = jit_block_src_gpa(b, st[q].src + j);
                    UINT8 v = guest_pages[g >> 12][g & 0xFFFu];
                    raw |= (UINT32)v << (8u * j); src[st[q].src + j] = v;
                }
                UINT32 hv; UINT8 hw;
                (void)jimp_site_bytes(st[q].kind, st[q].width, raw, &hv, &hw);
                __builtin_memcpy(at, &hv, hw);
            }
            g_imp_saved++;
            return TRUE;
        }
    }
    if (g_sg_killep && !g_sg_bulk_note) {             /* §smc-blkcap — 이 페이지(와 걸친 꼬리 페이지)는 «쓰기가 블록을 죽인다» (지금 세대)
                                                       *   ★HV 더티 페이지 알림 (§hyb-dirty) 은 자기 수정이 아니다 — 페이지를 «뜨겁다» 로 안 찍는다 */
        UINT32 pg = b->tag >> 12;
        if (pg < g_sg_npg) g_sg_killep[pg] = g_cpw_epoch;
        if (b->straddle) { pg = (b->tail_pg >> 12) & 0xFFFFFu; if (pg < g_sg_npg) g_sg_killep[pg] = g_cpw_epoch; }
    }
    sg_kill_block(b);
    return FALSE;
}
/* §smc-guard — 블록 하나를 죽인다: 들어오는 엣지를 스텁으로 → 장부 은퇴 → `valid = 0`.  호스트 코드는 지금 안 푼다 (슬롯이 미스
 *   경로로 재사용될 때 회수 — 도는 블록의 발밑이 안 사라진다).  핸들러의 무효화와 §6 정리(페이지 놓기)가 같은 한 벌을 쓴다. */
BOOLEAN g_sg_bulk_note;                             /* §hyb-dirty — run.c 가 더티 페이지를 알리는 동안 TRUE */
static void sg_kill_block(jit_block_t *b)
{
    if (b->code_len) jit_block_unlink(b);
    sg_retire(b);
    b->valid = 0;
    if (g_jit_link_from == b) g_jit_link_from = (jit_block_t *)0;   /* 드라이버가 이 블록에서 엣지를 이으려 들지 않게 */
}
/* EA 머리 방출기 (`jit_emit_fast_ea_head_live`) 와 모양 어휘. */
#include "guest/cpu/x86/jit/ea_head.inc"

static UINT64  g_flat_skips;               /* §flat-axis — 게이트·base 를 안 낸 접근 (번역 시간) */

/* ★쓰는 곳이 없다 — 지운 EA 카탈로그의 «마디 자리» 잔재. */
static const UINT8 EA_ARG_OFF[5] = { 0u, 1u, 2u, 3u, 7u };
static const UINT8 EA_ARG_CSZ[5] = { 1u, 1u, 1u, 4u, 1u };

/* EA 머리 — 그릇(`jea_t`)을 받는다. */
static int jit_emit_fast_ea_head_to_j(jit_emit_t *e, const jea_t *j, BOOLEAN is_write, UINT32 *sites, int *nsites)
{
    return jit_emit_fast_ea_head_live(e, j, is_write, g_xlate_mode, sites, nsites);
}

/* ── 부팅에 굽는 손 스텐실(꼬리 · 느린 팔)을 «통합 타입» 으로 ──────────────────────────────
 *
 * 모양: 바이트 + `jdone`(★목표를 **소비자가** 정하는 rel32) + `jea_off`/`k_off`(★배치가 아는 값).
 * ★정본은 live emitter 다 — 부팅에 한 번 돌려 굽고, `jlink_place` 가 놓는다. */
static UINT8 g_jbody_buf[JLINK_CAP_BYTES];

/* 구운 바이트 + 잡아 둔 구멍 자리 → 통합 조각 (아레나로). */
static void jbody_pack(jlink_frag_t *dst, const jit_emit_t *e,
                       const UINT32 *exit_off, unsigned nexit,
                       const UINT32 *slot_off, const UINT32 *k_off)
{
    static jlink_scratch_t sc;
    jlink_frag_t b;
    unsigned i;
    dst->built = 0;
    if (e->overflow || e->len > (UINT32)JLINK_CAP_BYTES) return;
    jlink_bind(&b, &sc);
    __builtin_memcpy(b.bytes, e->buf, e->len);
    b.len = (UINT16)e->len;
    for (i = 0; i < nexit; i++) {
        if (b.nexit >= JLINK_CAP_EXIT || exit_off[i] + 4u > e->len) return;
        b.exit[b.nexit++].off = (UINT16)exit_off[i];
    }
    /* ★T1 — 「블록의 사실」도 구멍이다.  이 조각엔 코드 구멍이 없으므로 (`nchole`
     *   0) 값 구멍 구간이 곧 배열 전체다. */
    if (slot_off) {
        if (*slot_off + 8u > e->len || b.nvhole >= JLINK_CAP_HOLE) return;
        b.vhole[b.nvhole].recipe = JLINK_RCP_JEA; b.vhole[b.nvhole].size = 8u;
        b.vhole[b.nvhole].nloc = 1u;
        b.vhole[b.nvhole].loc[0].off = (UINT16)*slot_off;
        b.vhole[b.nvhole].loc[0].bias = 0;
        b.nvhole++;
    }
    if (k_off) {
        if (*k_off + 4u > e->len || b.nvhole >= JLINK_CAP_HOLE) return;
        b.vhole[b.nvhole].recipe = JLINK_RCP_BLOCK_K; b.vhole[b.nvhole].size = 4u;
        b.vhole[b.nvhole].nloc = 1u;
        b.vhole[b.nvhole].loc[0].off = (UINT16)*k_off;
        b.vhole[b.nvhole].loc[0].bias = 0;
        b.nvhole++;
    }
    if (!jlink_pack(&b, &g_jlink_arena, dst)) { dst->built = 0; return; }
    dst->built = 1;
}


/* ── §jbody-bytecheck — 「놓은 바이트 == live emitter 바이트」 ────────────────
 * ★조각은 live emitter 를 «돌린 결과» 다.  그래서 대조가 공짜다 — 같은 인수로 live
 *   를 한 번 더 돌려 놓은 것과 댄다.
 * ★부팅이 됐다는 것으로 닫지 않는다: 편 그릇을 엉뚱한 자리에 쓰면 대개 죽지만
 *   «대개» 는 게이트가 아니다. */
static int jbody_place(jit_emit_t *e, const jlink_frag_t *st, UINT64 jea, UINT32 k,
                       UINT32 *jdone);   /* 정의는 바로 아래 */
#define JBODY_JEA_SENT  0xCAFEBABEDEADBEEFull
#define JBODY_K_SENT     0x1234ABCDu
static UINT8  g_jbody_ref[JLINK_CAP_BYTES];
static UINT32 g_jbody_ok, g_jbody_bad;

static void jbody_check(const jlink_frag_t *st, UINT32 reflen, UINT32 ref_jdone,
                        int has_jdone)
{
    UINT8 out[JLINK_CAP_BYTES];
    jit_emit_t e = { out, 0, (UINT32)sizeof out, 0, 0 , 0 };
    UINT32 jd = 0;
    if (!st->built) { g_jbody_bad++; return; }
    if (!jbody_place(&e, st, JBODY_JEA_SENT, JBODY_K_SENT, has_jdone ? &jd : (UINT32 *)0)
            || e.len != reflen
            || __builtin_memcmp(out, g_jbody_ref, reflen) != 0
            || (has_jdone && jd != ref_jdone)) { g_jbody_bad++; return; }
    g_jbody_ok++;
}

/* 놓기.  ★실패하면 **한 바이트도 안 남긴다** (len 을 되감는다). */
static int jbody_place(jit_emit_t *e, const jlink_frag_t *st, UINT64 jea, UINT32 k,
                       UINT32 *jdone)
{
    jlink_host_t H;
    UINT32 ex[JLINK_MAX_EXIT];
    int n = 0;
    UINT32 save = e->len;
    __builtin_memset(&H, 0, sizeof H);
    H.k = k; H.jea = jea; H.exits = ex; H.nexits = &n;
    /* ★이 조각들의 값 구멍은 전부 «블록의 사실»(TC) 이라 채우개가 없어도 된다 —
     *   재료를 쓰는 구멍이 하나라도 있으면 놓기가 거절한다. */
    if (!jlink_place(e, st, &H, 0u)
            || (jdone && n != 1)) {
        e->len = save; e->overflow = 0;
        return 0;
    }
    if (jdone) *jdone = ex[0];
    return 1;
}

/* ★rip 커밋(`je_commit_rip`)·`jit_emit_lea_ea` 는 `jit_regdisp.inc` 에 있다. */


/* ── ★★§sp-undo — 「STK 읽기의 SP 커밋은 그 명령이 «끝날 때까지» 잠정이다」 (2026-09-12) ──
 *
 * POP 은 SP 를 먼저 올린다 — 그래야 `POP SP`(값이 이긴다)와 `POP [SP+x]`(EA 는 올린 뒤의
 * SP)가 SDM 대로다.  그런데 그 «뒤» 에 오는 목적지 쓰기가 폴트할 수 있다: 세그먼트 적재
 * (`pop_sreg` → #GP/#NP/#SS) · 메모리 목적지(#PF/#GP) · far 복귀의 CS 적재.  실기는 그
 * 명령을 **재시작**하고 SP 는 그대로다.
 * ★되돌리기는 **디스패처**가 한다 — 스택 접근(레시피 6)이 «어느 명령(k)» 이 «어느 SP 에서» 커밋
 *   했는지를 여기 적고, 블록 런이 돌아온 뒤 「k 에서 bail 했다 = 그 명령이 안 끝났다」이면 SP 를
 *   되돌린다 (`jit_sp_undo_settle`).  자기수정 bail 은 «커밋 뒤» 라 되돌리지 않는다. */
typedef struct { UINT8 valid; UINT32 k; UINT64 sp; } jit_sp_undo_t;
static jit_sp_undo_t g_jit_sp_undo;
/* ★기록의 수명 = 그 명령 «안» — 기록을 남긴 명령(레시피 6)이 끝나는 자리에서 번역기가 지운다 (`g_xs.spundo`).  명령 도중
 *   bail 이면 지우기를 건너뛰어 기록이 남고(→ 되돌림), 명령이 끝났으면 지워져 있다.  그래서 블록 머리마다 지우지 않는다
 *   (전에는 머리가 지웠다 — 블록 넘어가기마다 저장 하나).  C 로 돌아오면 `jit_sp_undo_settle` 이 늘 지운다. */
static void jit_sp_undo_settle(jit_cpu_t *c, UINT32 done, UINT32 ninsn)
{
    if (!g_jit_sp_undo.valid) return;
    if (done < ninsn && done == g_jit_sp_undo.k && !g_selfmod_hit) c->gpr[4] = g_jit_sp_undo.sp;
    g_jit_sp_undo.valid = 0;
}

/* ★HLT 의 겹은 run.c 다 (`jit_helper_hlt`, ③ 2026-09-17) — 기다리는 일이 겹 안에 있고
 *   새 rip 이 얼굴이다.  여기엔 아무것도 없다. */

/* Pending synchronous fault raised by a JIT helper mid-block (DIV #DE, a stack
 * #SS, a BOUND #BR, …).  The helper that detects the fault records the vector and
 * error code here and bails (committed count); the executor (jit_run_one /
 * jit_step_one) — where c->rip has been advanced back to the faulting instruction,
 * the architectural fault-return address — delivers it through the JIT's
 * mode-appropriate vectoring.  The JIT thus raises the exception ITSELF rather than
 * redoing the instruction on the VM, so TEST mode can validate fault-raising ops
 * without a VM step. */
/* ★★낸 코드가 이 칸에 **직접 쓴다** (겹 호출 없음, `je_raise_fault`):
 *   dword [+0] = active(1) | vec<<8 · dword [+4] = err.  그 변위가 낸 바이트에 박혀 배치를 못박는다. */
static struct jit_fault_s { UINT8 active; UINT8 vec; UINT8 pad_[2]; INT32 err; } g_jit_fault;
_Static_assert(offsetof(struct jit_fault_s, vec) == 1 && offsetof(struct jit_fault_s, err) == 4,
               "g_jit_fault 의 배치가 조각(`je_raise_fault`)이 굽는 변위와 다르다");
static void jit_raise(UINT8 vec, INT32 err)
{ g_jit_fault.active = 1; g_jit_fault.vec = vec; g_jit_fault.err = err; }
/* C 겹(x87 등)이 폴트를 «무장» 하는 자리 — 전달은 디스패처(`jit_deliver_pending`)의 것.
 * ★낸 코드는 이 함수를 «부르지 않는다» — `je_raise_fault` 가 같은 칸에 바이트로 쓴다. */
JIT_ABI void jit_raise_fault(UINT8 vec, INT32 err) { JIT_XMM_GUARD(); jit_raise(vec, err); }   /* §xmm-res */

/* JIT IN/OUT helper — mirrors do_inout's device dispatch (set_rax → ioport_dispatch
 * → get_rax, with port pacing).  The emitted code has ALREADY set c->rip to the
 * next instruction before calling (so a device callback that snapshots CPU state
 * mid-dispatch — e.g. SMM via APM port 0xB2 — sees the resume RIP, as the jit
 * and the VM IOIO path do).  flags packs: bits0-7 = size (1/2/4), bit8 = is_in.
 * Data is AL/AX/EAX (c->gpr[0]) in/out, like do_inout.  No fault path (do_inout
 * has none).  flags bit9 = immediate-port form (for the 0xE9 marker check). */

/* Axis-5 IN/OUT permission pre-check (emitted BEFORE the rip advance + I/O).
 * Returns 1 and arms pm_fault(13,0) when the port is disallowed at the current CPL
 * (PM CPL>IOPL → TSS I/O bitmap; io_port_gp); the emitted IN/OUT then bails with
 * rip still at the faulting insn, so the JIT boundary (jit_deliver_pending) vectors
 * the #GP(0).  Returns 0 to proceed with the transfer.  Real mode / CPL<=IOPL / V86
 * short-circuit to 0 in io_port_gp — near-free on the hot path. */
JIT_ABI static UINT8 jit_helper_io_gp(jit_cpu_t *c, UINT32 port, UINT32 size)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    if (io_port_gp(c, (UINT16)port, size)) { pm_fault(13, 0); return 1u; }
    return 0u;
}
/* ★**누산기는 이 함수가 «만지지» 않는다** — `ioport_dispatch` 가 만진다.
 *
 * `v->ops->set_rax`/`get_rax` 는 JIT 경로에서 `g_jit_active_c->gpr[0]` 의 **별칭**
 * 이다 (`run.c` 의 `iops_set_rax`/`iops_get_rax`).  ∴ 장치가 `SET_AL`/`SET_AX`/
 * `SET_EAX` 로 누산기를 직접 갱신하고, 아래 대입은 그 값을 되쓰는 것뿐이다
 *   (장치를 부르기 전에 누산기를 지우면 `IN AL, DX` 가 AX 상위를 잃는다).
 *   flags = size | (is_in << 8) | (imm_port << 9) */
JIT_ABI void jit_helper_inout(jit_cpu_t *c, UINT32 port, UINT32 flags)
{
    vcpu_t  *v        = g_jit_vcpu;
    UINT32   size     = flags & 0xFFu;
    BOOLEAN  is_in    = (flags >> 8) & 1u;
    BOOLEAN  imm_port = (flags >> 9) & 1u;
    /* Verify-region marker: an immediate-form OUT 0xE9 (E6 E9) during markverify is
     * a region marker, not e9 debug output — toggle the region and SKIP the dispatch. */
    if (!is_in && port == 0xE9 && imm_port && jit_try_e9_marker(TRUE))
        return;
    v->ops->set_rax(v, c->gpr[0]);
    { ioport_io_t pio = { .port = (UINT16)port, .is_in = is_in, .size = (UINT8)size,
                          .is_rep = FALSE, .is_str = FALSE, .addr_size = 0, .seg = 0 };
      UINT32 pace_ns = ioport_pace_ns((UINT16)port);
      UINT64 pace_t0 = pace_ns ? tsc_rdtsc() : 0;
      jit_dev_enter();
      ioport_dispatch(&pio);
      jit_io_pace(c, (UINT16)port, pace_t0, pace_ns, 1);
      jit_dev_leave(); }
    c->gpr[0] = v->ops->get_rax(v);
}


/* ★★JIT 바이트가 부르는 «입구» — RSI = 편 그릇 (`jea_pack`), 블록에 표가 없다 (2026-09-17).
 *   여기서 펴서 `_j` 판에 넘긴다 — 규칙은 여전히 한 벌이다. */
/* ★§slow-census — 느린 길 «입구» 계수 (JIT_STATS 하트비트에 실린다).  빠른 길이 실제로 도는가는
 *   emit 계수기가 못 말한다 ([[feedback_an_emit_counter_cannot_see_a_runtime_fallback]]) — 여기가 런타임
 *   증거다: 읽기·RMW·쓰기·잔류읽기·잔류쓰기·x87 포인터 여섯 입구. */
static UINT64 g_slow_mem[6];
#define SLOW_MEM_TICK(i) (g_slow_mem[(i)]++)
/* 굽는 쪽 — 그릇을 편다.  안 펴지면 (필드 넘침) 죽는다: 조용히 다른 접근이 되는 길은 없다. */
static UINT64 jea_p_of(const jea_t *J)
{
    UINT64 p = 0;                                 /* strict 가 프로덕션(DEBUG_FREEZE=0)에선 돌아온다 — 그때 0 */
    if (!jea_pack_ok(J, &p)) jit_strict_die("그릇 팩", "jea_t 필드가 64 비트 자리를 넘쳤다");
    return p;
}

/* Pre-baked stencils for the slow block, one per (width, hr) — same 6 as the load
 * tail.  jea_off/k_off = the two patch-hole offsets within the captured bytes. */

/* Emit a guest-memory READ of operand L into host reg hr.  An inline TLB fast
 * path (jit_emit_fast_ea, paged static-RAM hit) loads straight through the cached
 * host pointer; any miss jumps to the §4 helper CALL (lmem_get) slow path — which
 * also handles a runtime #PF/MMIO/span by returning FALSE, whereupon the emitted
 * code bails returning `k` so the JIT redoes + fault-delivers.  The EA
 * descriptor rides as the slow path's movabs immediate (jea_pack) — no block table. */
/* ★★§ac-axis — #AC 정렬 검사는 «모드 워드의 축» 이다 (2026-09-17).
 *   `CR0.AM ∧ EFLAGS.AC ∧ CPL3`(`JIT_MODE_AC`)이 선 블록에서만, EA 머리 뒤(lin 이 RSI)에
 *   `test esi, w-1 ; jnz slow` 한 줄을 낸다 — 비정렬만 느린 길로 가고 거기서 `ac_check` 가 #AC 를
 *   낸다 (우선순위: 느린 길이 #PF/#GP 를 먼저 가린다).  AC 가 안 선 블록(우리 장면 전부·Win9x·DOS)
 *   은 바이트 0.  전에는 쓰기 꼬리가 `CR0.AM` 하나로 모든 쓰기를 느린 길에 보냈고(Linux·NT 는
 *   AM=1) 읽기 꼬리는 #AC 를 아예 안 봤다.  자연 경계가 있는 폭(2·4·8)만 — 나머지는 호출자가
 *   AC 블록에서 빠른 길을 안 낸다 (`ac_misaligned` 와 같은 규칙). */
static BOOLEAN jit_ac_w_ok(UINT8 w)
{ return !JIT_HAS_AC(g_xlate_mode) || w == 1u || w == 2u || w == 4u || w == 8u; }
static void jit_emit_ac_gate(jit_emit_t *e, UINT8 w, UINT32 *sites, int *nsites);   /* 몸은 jem 잎 뒤 */
/* ══════════════════════════════════════════════════════════════════════════
 * §store-native — 게스트 store 를 블록 안에서 «네이티브로» 끝낸다.
 *
 * 읽기는 TLB 검사를 잔류 꼬리에 인라인하지만, 쓰기는 폭과 무관하게 helper-CALL
 * 하나뿐이면 매 store 마다 pushfq / 인자 3개
 * 세팅 / CALL lmem_put_jit / popfq.  lmem_put 안에 이미 §fast 경로가 있으니 그
 * 게이트를 그대로 블록 안으로 옮기면 CALL 자체가 사라진다.
 *
 * ★게이트는 lmem_put 의 §fast 를 **한 줄씩 대조해** 옮긴 것이다(추정으로 옮기면
 * 조용히 갈라진다 — [[feedback_copy_the_rule_not_its_paraphrase]]):
 *   CR0.PG · 페이지 비걸침 · TLB valid/tag/fast/accessed/ **dirty** ·
 *   !(uacc && !us) · !(!rw && (uacc || wp))
 * 읽기 게이트와 다른 두 가지가 dirty 와 쓰기 권한이다.  dirty 를 요구하므로 D 비트
 * 는 이미 승격돼 있고 PTE 되쓰기 빚이 없다.
 *
 * ★값 저장 «말고» lmem_put 이 하던 나머지를 어떻게 갚는가 — §str-run 에서 비싸게
 * 배운 목록이다.  여기서는 갚는 대신 **그 일이 필요한 경우를 전부 slow 로 보낸다**:
 *   · wwatch_store  — JIT와 JIT 양쪽 store 의 «유일한 깔때기».  무장돼 있으면
 *                     네이티브 경로를 통째로 끈다(아래 게이트 워드).
 *   · dc_note_write — SMC 스탬프.  캐시된 디코드를 가진 128B 라인에 쓰면 slow 로
 *                     보내고, 거기서 lmem_put 이 스탬프를 올리고 lmem_put_jit 이
 *                     자기 블록 범위 검사·bail 까지 한다.  ∴ 자기수정 코드 정확성이
 *                     **네이티브 경로에서 구조적으로 유지된다**(검사를 옮긴 게 아니라
 *                     그 경우를 아예 안 맡는다).
 *   · vgatr_note_write / osa_store_watch / bp_sw — 전부 게이트 워드로.
 *   · #AC — CR0.AM 이 서 있으면 slow (DOS/Win9x 에선 사실상 없다).
 *
 * ★토글.  사용자 요구: 「디버깅하다 보면 특정 메모리 쓰기를 무조건 잡아야 하는데
 * 네이티브 상태에서는 까다롭다」.  그래서 게이트를 **전역 워드 하나**로 만들고 그것을
 * 발행된 코드가 매번 읽는다 — 끄면 **이미 번역된 블록까지 즉시** 옛 깔때기로 돌아온다
 * (번역 캐시 플러시 불필요).  워치포인트를 무장하면 자동으로 꺼진다.
 * ══════════════════════════════════════════════════════════════════════════ */
UINT32 g_jit_store_native_off = 1;   /* 0 = 네이티브 허용.  기본은 «막힘» — jit 초기화가 연다 */
/* §load-native — 읽기 워치포인트 무장 시 ≠0 → 읽기가 정본 깔때기(lmem_get_core, wwatch_load)로.
 * store 대칭.  기본 «막힘»(1) — 부팅에 res-tail 스텐실이 worst-case(§rdoff 있음)로 구워져
 * insn_bound 캡이 그걸 품게; jit_load_native_refresh 가 init 에서 실제 상태로 연다. */
UINT32 g_load_native_off = 1;
/* §store-native-stat — 「그 경로가 실제로 탔나」.  발행 시점에 결정되므로(스텐실을 한 번
 * 굽는다) 노브는 init 에서 읽는다.  꺼져 있으면 명령이 아예 안 나가 비용이 0 이다.
 * ★이게 없으면 「네이티브인데 왜 안 빨라지나」를 추측으로 답하게 된다. */
UINT64 g_store_native_hits, g_store_native_entry;
/* ★§store-native-stat — 「어느 게이트가 slow 로 보냈나」.  게이트마다 계수기를 두는
 * 대신 **통과 지점**을 세고 차분으로 읽는다 (통과 지점은 폴스루라 분기를 안 만든다):
 *     entry - pass_pre   = 옛 게이트들(노브·PG/AM·페이지걸침·TLB·워치포인트)
 *     pass_pre - pass_sf = **자기수정**
 *     pass_sf  - pass_sp = 128B 걸침        (w==1 은 검사가 없어 둘이 같다)
 *     pass_sp  - pass_dc = 디스크립터 라인
 *     hits - pass_dc     = 스탬프 추적 «범위 밖»(그 갈래는 desc 검사를 건너뛴다)
 * ★노브가 꺼져 있으면 이 바이트는 **아예 안 나간다**. */
UINT64 g_sn_pass_pre, g_sn_pass_sf, g_sn_pass_sp, g_sn_pass_dc;

void jit_store_native_refresh(void)
{
    UINT32 off = 0;
    if (!g_store_native_knob) off = 1;
#if DEBUG_MODE >= 1
    if (g_wwatch_hi)   off = 1;      /* §wwatch 무장 → 깔때기를 되살린다 */
#endif
    if (g_vgatr_gpa)   off = 1;      /* VGA 활동 기록기 */
    {   extern void pwatch_arm_once(void);
        pwatch_arm_once();
        if (g_pwatch_hi) off = 1;    /* §pwatch — 인라인 저장을 깔때기로 (물리 주소가 mem_write* 로 온다) */
    }
    {
        static int vram_watch = -1;
        if (vram_watch < 0) { const char *e = getenv("VRAM_WATCH"); vram_watch = (e && *e) ? 1 : 0; }
        if (vram_watch) off = 1;     /* §cpu-store-watch */
    }
    if (off != g_jit_store_native_off) {
        JLOGF("[jit] §store-native %a\n", (UINT64)(UINTN)(off ? "OFF (store 를 깔때기로 — observer 무장)"
                                                                    : "ON (블록 안에서 저장)"));
        g_jit_store_native_off = off;
        /* §wroff — 게이트가 스텐실에 «구워» 있으므로(런타임 게이트 없음) 전환 시 res-tail
         * 스텐실을 새 형태로 재-굽고 캐시를 통째 무효화한다 — 블록이 새 스텐실을 복사하도록.
         * 드문 디버그 이벤트라 비용 무관.  ★init 중엔(블록 0개) flush 는 no-op. */
        jit_build_res_tail_stencils();
        jit_flush_all();
        jit_stkproc_invalidate();          /* §opproc — 지연 굽기 proc 도 옛 꼬리 형태로 구워졌다 */
    }
}

/* 콘솔·노브용 공개 토글.  on=0 이면 영구 off, on=1 이면 «다른 이유가 없으면» on. */
void jit_store_native_set(int on)
{
    g_store_native_knob = on ? 1 : 0;
    jit_store_native_refresh();
}
int jit_store_native_is_on(void) { return !g_jit_store_native_off; }

/* §load-native — 읽기 워치포인트(g_rwatch_hi) 무장 시 읽기를 깔때기로.  store 대칭:
 * 전환 시 res-tail 스텐실 재-굽기 + flush(§rdoff 형태 반영).  드문 디버그 이벤트. */
void jit_load_native_refresh(void)
{
    UINT32 off = 0;
#if DEBUG_MODE >= 1
    if (g_rwatch_hi) off = 1;        /* §rwatch 무장 → 읽기를 lmem_get_core(wwatch_load)로 */
#endif
    if (off != g_load_native_off) {
        JLOGF("[jit] §load-native %a\n", (UINT64)(UINTN)(off ? "OFF (읽기를 깔때기로 — rwatch 무장)"
                                                                    : "ON (블록 안에서 읽기)"));
        g_load_native_off = off;
        jit_build_res_tail_stencils();   /* §rdoff — 읽기 꼬리 게이트 형태 재-굽기 */
        jit_flush_all();
        jit_stkproc_invalidate();          /* §opproc */
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * §res-access — 잔류 접근 (docs/cpu/dsl/DESIGN-RESIDENCY.md §3-a)
 *
 * 게스트 GPR 여덟이 고정 매핑으로 RAX..RBX·R12~R15 에 사는 블록 «안» 의 메모리 접근.
 * 위의 읽기/쓰기 경로(`jit_emit_mem_read_j`/`_write_j`)와 다른 점 셋:
 *   ① 값을 레지스터로 «가져오지» 않는다 — **RSI = 호스트 포인터** 를 만들고 본문이
 *      `op R?,[rsi]` / `op [rsi],R?` 로 메모리 피연산자를 직접 쓴다.
 *   ② 스크래치가 **RSI · RDI · R11** 뿐이다 (RAX/RCX/RDX 는 게스트 EAX/ECX/EDX).
 *      쓰기 꼬리의 SMC 스탬프가 «gpa · 라인 · 표 base» 셋을 동시에 들어 둘로는 안 된다
 *      — 그래서 R11 이다 (사용자 결정 2026-09-15).  잔류 사본의 `var` 는 R8~R10.
 *   ③ 느린 길은 겹이 값을 `g_jit_memscratch` 에 받고 **RSI = &scratch · RDI = 0** 으로
 *      본문에 들어간다 — 본문은 어느 길이었는지 모른다.  쓰기(STORE·RMW)는 본문 «뒤»
 *      의 둘째 구멍(`jit_emit_res_back_j`)이 `test rdi,rdi` 로 «느린 길이었으면 put» 한다.
 *      빠른 길의 RDI 는 TLB 항목/호스트 페이지 포인터라 0 이 아니다.
 *
 * ★이 경로는 `JIT_MEMF_RES` 가 선 구멍에서만 선다.
 * ★C 겹 앞뒤의 RAX/RCX/RDX: SysV 가 깨는 집이라 C 호출은 flush-8 → call → reload-8
 *   괄호 안에서 한다 (DESIGN-RESIDENCY §2-c · §12 `homes_live`).
 * ★정본은 이 live emitter 다 (꼬리는 §res-tail-stencil 이 부팅에 굽는다).
 * ══════════════════════════════════════════════════════════════════════════ */
#define JR_RESTMP  JR_R11     /* 접근 꼬리의 셋째 스크래치 (§1-c) */


/* ── 잔류 EA 머리 — `lea` 한 방 (DESIGN-RESIDENCY §3 · §3-a) ──────────────────
 *
 * base/index 가 «집»(고정 매핑)에 이미 있다 — 브릿지가 적재했다(`H->eahome`).  ∴ 레지스터
 * 파일을 읽지 않고 `lea esi, [homeB + homeI*2^s + disp]` 한 줄이다.  항상 SIB · mod≠00
 * (`je_mem` 의 `fixed`) — R12/R13/RBP 가 base 여도 균일하다 (§1-a).
 * ★16 비트 주소 크기는 «뒤에서» 접는다: 합의 하위 16 비트는 피연산자의 하위 16 비트에만
 *   달려 있으므로 앞 마스킹이 필요 없다.  32 비트 lea 의 결과는 64 비트로 0 확장된다.
 * ★`lea` 는 플래그를 안 건드린다.  «값에 달린 주소»(`add`)만 `add` 라 플래그를 깨는데,
 *   호출처가 브래킷 안이다.
 * ★세그먼트 변환은 `jit_emit_ea_segtrans_live` — RSI 목적 · RDI 스크래치. */
/* §opproc — plan 레인 proc 판의 메모리 열쇠: 셸이 EA(접은 오프셋)를 RSI 에 실었고 머리가 R10 에도 옮겨 두었다 — 빠른 길 머리는
 *   아무것도 안 낸다 (`0 + R10` 을 다시 만들 뿐이다).  ★덧셈 레지스터 표지는 R10 그대로 — 느린 길(착지 · 앞 proc)은 RSI 가
 *   lin · 호스트 포인터로 바뀐 뒤 그 표지로 주소를 «다시» 세운다 (RSI 를 표지로 두면 엉뚱한 주소 — 2026-10-15 FreeDOS 부팅 실패). */
static BOOLEAN g_pbake_ea_rsi;
#define JEA_EA_IN_RSI(j) (g_pbake_ea_rsi && (j)->add == JR_R10 && (j)->base == 0xFFu && (j)->index == 0xFFu && (j)->disp == 0)
static int jit_emit_res_ea_head(jit_emit_t *e, const jea_t *j, BOOLEAN is_write,
                                UINT32 *sites, int *nsites);   /* 몸은 jem 잎 뒤 */

/* 잔류 꼬리 — 빠른 길.  들어올 때 RSI = lin, 나갈 때 **RSI = 호스트 포인터** (RDI ≠ 0).
 * `wr`=0 은 읽기 게이트, `wr`=1 은 쓰기 게이트(+ SMC 스탬프 «제자리»).  게이트 조건은
 * `lmem_get`/`lmem_put` 의 §fast 게이트와 같다 — 추정으로 옮기지 않는다
 * ([[feedback_copy_the_rule_not_its_paraphrase]]).
 * 못 가는 조건은 전부 slow 로 (여기서는 폴트를 구현하지 않는다).
 * 반환: `jmp done` 의 rel32 자리.  slow 자리들은 함수 끝(= 느린 길의 시작)에 맞춘다. */
/* ★§res-dup — `xslow`/`nxslow` 가 오면 «열린» 판이다: 빠른 길은 `jmp done` 없이 **떨어지고**, 느린 분기(jcc)들은
 *   잇지 않은 채 자리로 내보낸다 (스텐실의 exits).  호출처(중간 구멍)가 `slow:` 에서 전부 잇는다.  반환값은 0. */
/* ★§tlb-hash — 낸 코드가 TLB 칸을 세는 식 (`TLB_IDX`, jit_internal.h 와 같은 식).  입력과 dst 는 달라야 한다.
 *   je_tlb_slot_pg     dst = TLB_IDX(pg) << TLB_ENT_SHIFT  — 플래그를 쓴다
 *   je_tlb_pre_*_nf    플래그 없이 dst 의 하위 12 비트 = TLB_IDX(…) 를 만든다 (윗비트는 쓰레기 — 뒤따르는 shlx/shrx 가 지운다).
 *                      tmp 는 스크래치. */
static void je_tlb_slot_pg(jit_emit_t *e, UINT8 dst, UINT8 pg)
{
    je_mov_rr_w(e, 4u, dst, pg); je_shift_ri(e, 5u, 4u, dst, 8u); je_alu_rr(e, JALU_ADD, 4u, dst, pg);
    je_alu_ri(e, JALU_AND, 4u, dst, TLB_N - 1u); je_shift_ri(e, 4u, 4u, dst, (UINT8)TLB_ENT_SHIFT);
}
static void je_tlb_pre_lin_nf(jit_emit_t *e, UINT8 dst, UINT8 lin, UINT8 tmp)
{ je_rorx(e, 4u, dst, lin, 12u); je_rorx(e, 4u, tmp, lin, 20u); je_lea_bi(e, 4u, dst, dst, tmp, 0); }
static void je_tlb_pre_pg_nf(jit_emit_t *e, UINT8 dst, UINT8 pg, UINT8 tmp)
{ je_rorx(e, 4u, tmp, pg, 8u); je_lea_bi(e, 4u, dst, pg, tmp, 0); }

/* ── ★★§res-tail-stencil — 잔류 TLB 꼬리를 «축으로 굽는다» (2026-09-17, 사용자 방향) ────────
 *
 * (w, wr) 두 축에만 갈리는 고정 바이트라 접근마다 `je_*` 60 여 번으로 살아서 굽지 않는다
 *   (SPEEDTEST 실측: Win95 부팅 번역 16 % 중 이 꼬리가 3.7 % 였다).
 * ★정본은 그대로 `jpr_tail_a` (jit_proc_rcp.inc — 시작 때 굽는 고정 바이트라 C 레시피) 다 — 부팅에 한 번 돌려 굽고, 대조(`jbody_check`)로 같은
 *   바이트임을 본다.  구멍은 jbody 가 이미 아는 셋: 느린 팔로 가는 jcc 들(exits) · 블록 gpa/nbytes
 *   (§blk-const TC, 쓰기만) · `jdone`.  축: w ∈ {1,2,4,6,8} × wr ∈ {0,1} = 10 벌. */
/* ══ ★★§mem-b — 잔류 접근 앞 구멍의 «플래그 중립» 판 (DESIGN-FLAGS-RESIDENT §메모리 꼬리 B, 2026-09-27) ══════════
 *
 * A 판(지금까지)은 앞 구멍 전체를 `pushfq … popfq` 로 감쌌다 — 접근마다 ≈5 ns.  B 판은 빠른 길의 산술을 전부
 * 플래그를 안 건드리는 명령(`lea` · `mov` · `not` · BMI2 `rorx`/`shlx`/`shrx`)으로 짜고, 느린 길 조건을
 * «0 이면 빠른 길» 인 지표로 모아 `jrcxz` 로 가른다.  브래킷은 느린 길(`slow:`)에서만 연다.
 * ★스크래치: RSI(lin) · RDI · R11 · RCX.  RCX 는 게스트 ECX 의 집이라 앞 구멍 머리에서 `push rcx` 로 대피하고
 *   빠른 길 끝·느린 길 착지에서 `pop rcx` 로 되돌린다.  지표는 셋째 레지스터 없이 모으려고 «검사마다» 가른다
 *   (세그 · 태그+걸침 · 자기 블록) — `jrcxz +5 ; jmp slow`.  빠른 길에서 셋 다 예측 적중이다.
 * ★판 선택: 기동 시 CPUID BMI2 ∧ AVX2 (Intel SKD002 — AVX 없는 Skylake Pentium/Celeron 은 BMI2 비트가 거짓으로
 *   선다) ∧ 노브 `JIT_MEM_NEUTRAL`≠0.  블록 단위 제외: #AC 축(`JIT_MODE_AC`) · §mem-stat · 워치(§wroff/§rdoff) —
 *   전부 A 로.  쓰기는 nbytes 자리를 등록할 칸이 남아 있어야 한다 (B 의 자리표시자는 «전부 느린 길» 이 아니다).
 * ★정본 규칙은 A 꼬리(`jpr_tail_a` · 블록은 jem `tail_a`)와 세그 게이트(`seg_access_vec` → `segfb`)다 — 여기는 같은 판정을
 *   다른 명령으로 낸 둘째 렌더링이다.  A/B 는 노브로 바꿔 같은 캠페인을 돌려 대조한다. */
static BOOLEAN g_mem_b;                         /* 기동 시 확정 (`jit_mem_b_init`) */
static UINT64  g_mem_b_front, g_mem_a_front;    /* 계수 — B/A 로 낸 앞 구멍 수 (JIT_STATS) */
static jlink_frag_t g_jit_res_tail_b_rd[14];    /* 닫힌 읽기 꼬리: w(7) × cpl3(2) */
static jlink_frag_t g_jit_res_tail_b_wo[14];    /* 열린 쓰기 꼬리: w(7) × cpl3(2) */
/* ★§z0-merge — Z0 블록의 ES·SS·DS 접근: 머리가 세그 게이트 결과(0 / 0xFFFFFFFF)를 분기하지 않고 RSI 상위 32 비트에 싣고,
 *   꼬리가 그것을 태그 판정과 더해 `jrcxz` 하나로 가른다 (빠른 길의 taken 분기 자리 하나가 빠진다).  느린 착지는 들어가자마자
 *   `mov esi,esi` 로 상위를 지우고, 장치 우선 착지 앞에서는 «상위 ≠ 0 → 일반 착지» 로 다시 가른다 (세그 폴트가 장치보다 앞선다).
 *   g_z0_merge = 호출자(B 판 앞 구멍 둘)가 이번 접근에 합치기를 원한다 · e 의 반환: 머리가 실제로 실었나(g_z0_stashed). */
static jlink_frag_t g_jit_res_tail_b_rd_m[14], g_jit_res_tail_b_wo_m[14];
static BOOLEAN g_z0_merge, g_z0_stashed, g_z0_tail_build;
static BOOLEAN g_stub_nogate;   /* §stub2 — EA 머리가 게이트 «앞» 에서 멈춘다 (jit_stub2.inc) */
static BOOLEAN g_stub_spc_req, g_stub_spc_done;   /* §stk-commit — 스택 레시피가 묻는다 · 스텁 판이 SP 커밋을 맡았나 (jit_stub2.inc) */
static const jlink_material_t *g_stub_pre;   /* 스택 쓰기가 «스텁 판이 된다» 를 이미 물었다 — 그 r11 꼴 재료 (쓰기 재료 접근 헬퍼가 한 번 쓰고 지운다) */
/* ★§stkproc — 스택 proc 을 굽는 중이다.  그동안 접근 레시피는 인라인이고 k 는 표지(`JIT_K_RT` — 이탈값 done 칸의 끝)를 즉치로
 *   굽는다.  bail 이 그 표지로 나오면 C 가 블록의 proc 호출 자리 표에서 진짜 k 를 찾는다 (§prc-k, `jit_bail_k_fix`). */
static BOOLEAN g_pbake_on;
static BOOLEAN g_pbake_land_defer;              /* §opproc ④ — 창 판 plan 레인 proc: 착지(읽기 · 쓰기의 느린 몫)를 proc 끝(ret 뒤)으로 모은다 */
static BOOLEAN g_pbake_land_inline;             /*    그래도 그 자리에서 낸 착지가 있었다 (그러면 SMC 검사는 빠른 길에) */
#define JIT_K_RT 0x7FFu
/* ★착지 — 뒤집은 꼬리: 닫힌 읽기(합친 판)의 꼬리가 판정을 뒤집어(통과 = RCX ≠ 0) `jrcxz rel8 → 착지` 를 «안 타는» 분기로 내고
 *   곧장 재료로 흐른다.  창 꼴은 꼬리 nop8 의 rel24 가 착지를 짚는다 (폴트 처리기가 거기로).
 *   ★블록 번역의 착지는 jem 방출 함수 안의 고정 라벨이다 (생성기가 rel8 도달을 증명한다 — DESIGN-JIT-EMIT-C §9.13) — 아래 칸 ·
 *   `g_land_far` · `g_land_fail` 은 proc 굽기 (C 레시피 `jpr_*`) 만 쓴다: 착지를 그 접근의 DONE 자리에서 내고 (`jpr_land_flush`),
 *   rel8 이 안 닿으면 그 접근을 뒤집지 않은 꼬리로 다시 낸다.  남는 것은 plan 레인 창 판 proc 이 proc 끝으로 미룬 것뿐이다 (§opproc ④). */
/* mcopy · trap0 — §mat-hole x87: 착지가 재료 사본(gs 없이)을 내고 빠른 길 사본(trap0)의 fp-site 를 그 사본에도 적는다 (창 꼴). */
typedef struct { UINT32 site, done, pk; UINT8 dev, ix, wi, cpl3;
                 UINT8 kind, homes, res, wf, np, win; UINT32 k, len; UINT64 p;
                 UINT8 mcopy; UINT32 trap0;
                 jlink_material_t mat; } jit_land_t;   /* win: 창 꼴 (§win-frag) · kind 2 = 재료 읽기 (§mat-hole — 착지가 재료 사본을 낸다) */   /* kind 0 = 닫힌 읽기 · 1 = x87 포인터 */
#define JIT_LAND_MAX 16u
static jit_land_t g_land[JIT_LAND_MAX];
static unsigned  g_land_n;
static BOOLEAN   g_land_far, g_land_tail;
static UINT32    g_land_site;
static BOOLEAN   g_land_fail;                     /* 중간 구멍의 rel8 이 안 닿았다 — 번역 루프가 명령을 되감는다 */
/* 착지 칸 — 낼 때까지와 proc 끝으로 미룬 것 (proc 하나의 접근 수만큼).  넘치면 설계 밖이다: ★★ 로 알린다.  k 는 짐(pk)의 하위
 *   16 비트에 실린다 — 블록 명령 수 ≤ JIT_MAX_INSN(1024) 라 실제 번역에선 못 닿는다 (자체 검사 놓기는 표지값 JBODY_K_SENT 로 밖). */
/* ★§win-np — 창 자리 + FLAT(ES·SS·DS) 이면 EA 머리가 `lea` 뿐이라 RCX 를 안 쓴다 → `push rcx`/`pop rcx` 를 안 낸다.  착지가 보는
 *   «[rsp] = 게스트 ECX» 는 폴트 처리기가 쌓는다 (mmu.c — 옛 꼬리에서도 pop 뒤에 폴트하므로 같다).  뒤집은 꼬리를 낼지는 push «앞» 에
 *   정해야 하므로 그 판정을 미리 본다 (굽기는 g_land_far 를 따른다).  참인데 못 내면 ★★ (조용히 어긋나지 않게). */
static BOOLEAN g_win_np;                          /* 지금 내는 꼬리가 push/pop 없는 판 (꼬리가 본다) */
static BOOLEAN g_win_ro_np;                       /* 열린 쓰기 구멍의 꼬리가 그 판이었다 (중간 구멍의 인접 검사) */
static BOOLEAN jit_land_room(UINT32 k)       /* FALSE = ★★ 를 찍었다 — 호출자는 뒤집지 않은 꼬리로 (배열 밖에 안 쓴다) */
{
    if (g_land_n >= JIT_LAND_MAX) { jit_strict_die("§land", "착지 칸이 JIT_LAND_MAX 를 넘었다"); return FALSE; }
    if (k > 0xFFFFu)            { jit_strict_die("§land", "명령 색인 k 가 짐의 16 비트를 넘었다"); return FALSE; }
    return TRUE;
}
/* 이 번역이 창을 쓰나 — 노브 ∧ 블록 페이지가 «같은 페이지의 블록이 쓰기로 블록을 죽인» 페이지(자기 페이지 무효화)가 아님.
 *   그런 페이지(testcpu 하네스가 같은 페이지의 코드 버퍼를 다시 쓴다 · 자기 수정 COM)의 블록은 거기 쓰는 접근이 읽기 전용 창에
 *   폴트하고 블록째 재번역돼 자리 학습(mmu.c 뜨거운 자리)도 못 따라간다 — 그 블록은 옛 꼬리로.
 *   ★«쓰기가 블록을 죽인 적이 있나» (`g_sg_killbits`) 나 «페이지 폴트 수» 로 가르면 안 된다: DOS 의 COM 적재 · q* 커널의 코드 생성
 *   같은 «다른 페이지에서 한 번» 쓰는 것까지 걸려 그 페이지가 창을 영영 잃는다 (real 모드 이득 0 · q96 0.67 → 0.93, 2026-10-02 실측).
 *   가르는 것은 쓴 «주체» 가 같은 페이지에 사느냐다 — `sg_note_write` 의 무효화 자리에서 `jit_cur_block()` 으로 센다. */
/* ★표시는 세대로 풀린다 (`win_selfkill_hot` — §smc-blkcap 과 같은 규칙 · DESIGN-SMC-PAGE-GUARD §6). */
static BOOLEAN   g_win_xl;
static BOOLEAN jit_win_np_ok(const jea_t *J)
{
    return g_win_xl && !g_land_far && g_land_n < JIT_LAND_MAX
        && JIT_IS_FLAT(g_xlate_mode) && (J->seg == VM_SEG_ES || J->seg == VM_SEG_SS || J->seg == VM_SEG_DS);
}
/* §win-a — dst = src − zext32(src) = (src 의 상위 32 비트) << 32.  `mov` · `not` · `lea` 뿐 (플래그 · BMI2 무관) — B 판의
 *   `rorx` 로 «상위를 내렸다 다시 올리는» 두 걸음을 한 번에 한다.  tmp 는 깬다 (dst 와 src 는 같아도 된다). */
static void ja_hi_part(jit_emit_t *e, UINT8 dst, UINT8 src, UINT8 tmp)
{
    je_mov_rr_w(e, 4u, tmp, src);
    je_not64(e, tmp);
    je_lea_bi(e, 8u, dst, src, tmp, 1);
}
/* ★§zdw — ZD 창에서 «고친» 창 자리의 서두: 게이트 없는 자리는 RSI 상위가 늘 0 이라 물러서기 스텁의 «세그 게이트 (RSI 상위)»
 *   판정이 하한을 못 본다 — 선형 < JIT_ZDW_LIMMAX + 1 (ZD 부류의 하한 아래가 다 거기) 이면 상위를 실패로 적는다 (보수: 한계 위 64 KB
 *   안의 정상 접근도 느린 길 `mem_get` 이 정확히 판정한다).  RSI 상위가 이미 서 있으면 (게이트 자리) 그대로 0 이 아니다.
 *   RCX · RDI 를 깬다 · 플래그 무관. */
static void jit_emit_zdw_low_mark(jit_emit_t *e)
{
    je_lea_d64(e, JR_RCX, JR_RSI, -(INT32)(JIT_ZDW_LIMMAX + 1u));   /* rcx = rsi − 64 KB (64 비트) */
    ja_hi_part(e, JR_RCX, JR_RCX, JR_RDI);                           /* rcx = 그 상위 << 32 (아래면 1…1) */
    je_lea_bi(e, 8u, JR_RSI, JR_RSI, JR_RCX, 0);                     /* RSI 상위 += */
}
/* §stub-a — 스텁 몸의 시프트 · TLB 색인.  B 판 = BMI2 (플래그 무관 · 개수 레지스터 `cr` 를 깬다) · A 판 = 보통 시프트
 *   (`cr` 를 안 쓴다) — A 판은 그 구간을 `jx_open` … `jx_close` (pushfq … popfq) 가 감싼다.  분기(jrcxz · jmp)는 괄호와 무관하다. */
static void jx_open(jit_emit_t *e)  { if (!g_mem_b) je_u8(e, 0x9C); }
static void jx_close(jit_emit_t *e) { if (!g_mem_b) je_u8(e, 0x9D); }
/* 개수를 `cr` 에 싣는다 (B 판만 — 같은 개수의 시프트가 잇따르면 한 번) */
static void jx_cnt(jit_emit_t *e, UINT8 cr, UINT8 n) { if (g_mem_b) je_mov_imm(e, cr, n); }
/* 시프트 하나 — B 판은 `cr` 에 이미 실린 개수 · A 판은 즉치 `n` */
static void jx_shx(jit_emit_t *e, UINT8 sub, UINT8 w, UINT8 dst, UINT8 src, UINT8 n, UINT8 cr)   /* sub 4 = shl · 5 = shr */
{
    if (g_mem_b) { if (sub == 4u) je_shlx(e, w, dst, src, cr); else je_shrx(e, w, dst, src, cr); return; }
    if (dst != src) { if (w == 8u) je_mov_rr64(e, dst, src); else je_mov_rr_w(e, 4u, dst, src); }
    je_shift_ri(e, sub, w, dst, n);
}
static void jx_shift_i(jit_emit_t *e, UINT8 sub, UINT8 w, UINT8 dst, UINT8 src, UINT8 n, UINT8 cr)
{
    jx_cnt(e, cr, n); jx_shx(e, sub, w, dst, src, n, cr);
}
/* dst = TLB_IDX(lin >> 12) << TLB_ENT_SHIFT (§tlb-hash) — RCX 를 깬다 */
static void jx_tlb_off_lin(jit_emit_t *e, UINT8 dst, UINT8 lin)
{
    const unsigned LN = (unsigned)__builtin_ctz(TLB_N);
    if (g_mem_b) {
        je_tlb_pre_lin_nf(e, dst, lin, JR_RCX);
        je_mov_imm(e, JR_RCX, 32u - LN);                 je_shlx(e, 4u, dst, dst, JR_RCX);
        je_mov_imm(e, JR_RCX, 32u - LN - TLB_ENT_SHIFT); je_shrx(e, 4u, dst, dst, JR_RCX);
        return;
    }
    je_mov_rr_w(e, 4u, JR_RCX, lin); je_shift_ri(e, 5u, 4u, JR_RCX, 12u);
    je_tlb_slot_pg(e, dst, JR_RCX);
}
/* dst = TLB_IDX(pg) << TLB_ENT_SHIFT — RCX 를 깬다 (dst ≠ pg) */
static void jx_tlb_off_pg(jit_emit_t *e, UINT8 dst, UINT8 pg)
{
    const unsigned LN = (unsigned)__builtin_ctz(TLB_N);
    if (g_mem_b) {
        je_tlb_pre_pg_nf(e, dst, pg, JR_RCX);
        je_mov_imm(e, JR_RCX, 32u - LN);                 je_shlx(e, 4u, dst, dst, JR_RCX);
        je_mov_imm(e, JR_RCX, 32u - LN - TLB_ENT_SHIFT); je_shrx(e, 4u, dst, dst, JR_RCX);
        return;
    }
    je_tlb_slot_pg(e, dst, pg);
}
/* `jrcxz +n ; [popfq] ; jmp rel32` — RCX ≠ 0 이면 (괄호를 풀고) 밖으로.  jmp 자리를 돌려준다 */
static UINT32 jx_out_if_rcx(jit_emit_t *e)
{
    je_u8(e, 0xE3); je_u8(e, g_mem_b ? 5u : 6u);
    jx_close(e);
    return je_jmp_fwd(e);
}
/* ★§win-frag — 앞 구멍의 창 꼴.  본문 바이트에는 gs 가 없다 — 창 꼴은 구멍이 고르고 자기가 내는 바이트에 gs 를 붙인다:
 *   재료 구멍(읽기 · 쓰기 · RMW · x87 — 손 레시피(스택 · 문자열 · LEAVE)도 재료로 부른다)은 재료 사본에.
 *   재료 없는 앞 구멍(32 비트 먼 포인터의 닫힌 읽기)은 창 꼴을 안 낸다. */
static UINT8   g_win_need;        /* 이 앞 구멍: 0 창 금지 · 2 구멍이 고른다 (못 내면 비-창) */
static UINT8   g_win_wfa;         /* 구멍 바로 뒤 명령의 덮음 (`jlink_chole_t.wfa` 꼴) */
static BOOLEAN g_win_now;         /* 꼬리가 창 꼴로 낸다 */
static UINT8   g_win_wfl;         /* 그 첫 접근의 길이·목적 레지스터 (`jlink_chole_t.wfl` 꼴 — 꼬리의 nop8 에 싣는다) */
static BOOLEAN g_win_did;         /* 이 앞 구멍이 창 꼴이었다 */
static BOOLEAN jit_win_frag_on(void)
{
    /* 블록 단위로 B 판을 안 쓰는 판(`jit_mem_b_use` 의 앞 줄 — #AC 축 · §mem-stat · 네이티브 끔 노브)은 창 꼴이 못 선다: 고르지 않는다.
     *   고르고 되감으면 그 명령의 창 밖 착지까지 꺼진다. */
    return g_win_xl && !g_land_far && !g_mem_stat && !JIT_HAS_AC(g_xlate_mode)
        && !g_load_native_off && !g_jit_store_native_off;
}
/* 이 앞 구멍이 창 꼴로 갈 수 있나 — 구멍 바로 뒤 명령(재료 · 손 레시피 본문의 첫 명령)이 구간 [lin, lin+w) 를 그 종류로 통째로
 *   덮을 때만 (그 명령이 폴트 자리).  재료는 굽기가 폭 전체를 검증했다; 덮지 않으면 일반 꼬리 (탐침은 없다 — 읽고 되쓰는 쓰기
 *   탐침은 동시 쓰기와 겹치면 값을 되돌리고, 장치 페이지면 읽기가 먼저 폴트해 «쓰기» 를 잃는다). */
/* 창 자리가 서나 — 재료가 그 폭을 그 종류로 덮는다 (`wfa` — x87 은 그 op 가 자기 폭을 덮는다) ∧ 창 꼴이 서는 블록 */
static BOOLEAN jit_win_cover(UINT8 wfa, BOOLEAN wr, UINT8 w)
{
    const BOOLEAN cover = (wfa & JE_WFA_SELF) != 0u || ((wfa & 0xFu) == w && (wfa & (wr ? JE_WFA_WR : JE_WFA_RD)) != 0u);
    return cover && jit_win_frag_on();
}
static BOOLEAN jit_win_front(BOOLEAN wr, UINT8 w)
{
    return g_win_need && jit_win_cover(g_win_wfa, wr, w);
}
static void win_note_selfkill(UINT32 pg)
{
    const jit_block_t *cb;
    if (!g_win_on || pg >= (1u << 20)) return;
    cb = jit_cur_block();
    if (!cb || (cb->tag >> 12) != pg) return;
    if (!g_win_selfkill) {
        g_win_selfkill = (UINT8 *)calloc(1u << 20, 1); g_win_selfkill_ep = (UINT32 *)calloc(1u << 20, sizeof *g_win_selfkill_ep);
        if (!g_win_selfkill || !g_win_selfkill_ep) { free(g_win_selfkill); free(g_win_selfkill_ep); g_win_selfkill = NULL; g_win_selfkill_ep = NULL; return; }
    }
    if ((UINT32)(g_cpw_epoch - g_win_selfkill_ep[pg]) > SG_KILL_HOT_EPOCHS) g_win_selfkill[pg] = 0u;   /* 식었다 — 새로 센다 */
    if (g_win_selfkill[pg] < 255u) g_win_selfkill[pg]++;
    g_win_selfkill_ep[pg] = g_cpw_epoch;
}
/* §win-frag 계수 (번역 시간 누적): [3] = 손 레시피(스택·문자열·LEAVE) · x87 이 창 꼴로 갔다.  [0..2] 는 쓰지 않는다. */
UINT64           g_win_sites, g_win_rej[4];
static void jit_win_patch(jit_emit_t *e, UINT32 site)        /* 자리 nop8 의 착지 rel24 ← 지금 자리 (§win-land) */
{
    const INT32 d_ = (INT32)e->len - (INT32)(site + 3u);
    if (d_ < -(1 << 23) || d_ >= (1 << 23)) { e->overflow = 1; return; }
    e->buf[site] = (UINT8)d_; e->buf[site + 1u] = (UINT8)(d_ >> 8); e->buf[site + 2u] = (UINT8)(d_ >> 16);
    {   UINT64 n_ = ++g_win_sites, p10_ = 1;          /* 커버리지 — 캠페인은 kill -9 로 끝내 atexit 보고가 없다 · 기본 판이라 10 의 거듭제곱마다 */
        while (p10_ < n_) p10_ *= 10;
        if (p10_ == n_) engine_log("[jit] §win0: 창 자리 %lu (번역 시간 누적)\n", n_); }
}
static UINT32 g_mem_b_head_max;                 /* §insn-bound — B 머리(push·EA·SS 폭·세그 게이트·base) 실측 최대 */

/* ★§pacer — `JIT_PACE` (docs/cpu/DESIGN-PACER.md).  기본 = 5 (max, §11) · 0 = 끔: 낸 바이트가 예전과 같다 · 1 = 사이클 장부만 (`c->cyc` —
 *   블록 출구 표 · 엣지 팔 · 블록 안 되돌기 · 드라이버 홉이 청구한다).  페이서(기다리기)는 다음 단계. */
static UINT8 g_pace_on;
static UINT32 jit_pace_exit_cyc(UINT32 v, BOOLEAN taken);   /* jit_plan_run.inc */
void jit_pace_set_hybrid(BOOLEAN on);                       /* jit_plan_run.inc — §mode-g */
static UINT32  g_pace_slow;  /* §cpu-slow — CPU Speed 1/2 … 1/64: 모델 클럭 >> 이 값으로 고정 (0 = 실시간 · max 에선 0) */
static BOOLEAN g_pace_max;   /* §pace-max (JIT_PACE=5) — 4 와 같은 판 + 페이서 클럭을 호스트 처리량에 맞춘다 (DESIGN-PACER §11) */
static UINT32 g_pace_quant_us, g_pace_debt_us;   /* §pacer (JIT_PACE=2) — 한도를 «지금 + 퀀텀» 으로 · 빚은 이만큼만 갚는다 */
/* ★§mode-g (사용자 11-22) — 번역 코드는 실행 모드와 상관없이 «같은 JIT» (부팅 때 CPU Speed 로 정한 페이서 판) 이다.  실행 모드가
 *   고르는 것은 G 의 원천 하나: JIT_ONLY = 장부 · HYBRID = 시계 (D2 — JIT 구간도 HV 와 같은 벽시계).  HYBRID 에서는 엔진이 JIT 여도
 *   «JIT 를 떠난» 상태 (§gt-leave) 로 돈다 — 장부 청구는 굽힌 대로 하되 기다리지 않고, 포트 시간은 페이서 없는 판처럼 C 가 낸다. */
static BOOLEAN g_gt_hyb;
UINT8 jit_pace_mode(void) { return g_pace_on; }
BOOLEAN jit_pace_paced(void) { return g_pace_on == 2u || (g_pace_on == 4u && !g_gt_hyb); }
BOOLEAN jit_pace_g_ledger(void) { return g_pace_on == 4u && !g_gt_hyb; }   /* G 가 장부 (HLT 가 마감을 vCPU 에서 발화한다) */   /* 페이서가 기다린다 — 다른 자리는 스스로 안 기다린다 */
/* ★§pacer 보고 — 장부의 항목별 합 (2 초마다 `[pace-cat]`, 86Box OSA_CYCSTAT 과 같은 칸): 0 MMIO(장치 버스) · 1 REP · 2 IO 포트 · 3 사건.
 *   나머지 = 블록 출구 표(명령 비용).  직행 썽크는 [0] 에 `add [abs32], rax` 로 더한다. */
UINT64 g_pace_cat[4];
INT64  g_pace_rep_neg[7];
INT64  g_pace_io_extra;     /* §io-ns — 포트 청구 중 «모델 클럭 기준» 을 넘는 몫 (max 모드에서 클럭 ≠ 모델) — 조정기가 뺀다 */
UINT64 g_pace_spin_cyc;     /* §pace-max — «시간을 재는» 루프 관용구가 예산까지 한 번에 청구한 사이클 누적 (호스트 실행이 아니다 — 처리량에서 뺀다) */
/* 사건 비용 (§5.2) · 버스·장치 시간 (§5.3) — 장부에 더한다.  끄면 아무것도 안 한다. */
void jit_pace_ev(jit_cpu_t *c, UINT32 ev, UINT64 count)
{
    if (g_pace_on) {
        UINT64 v = (UINT64)cpu_timing_event((cpu_timing_ev_t)ev) * count;
        c->cyc_left -= (INT64)v;
        g_pace_cat[ev >= (UINT32)CPU_EV_REP_INS ? 1 : 3] += v;
    }
}
/* ★§pacer — REP 런을 예산에서 자른다 (DESIGN-PACER §9.9).  실기의 REP 는 원소 경계에서 끊긴다 — RCX·RSI·RDI 를 갱신한 채
 *   RIP 는 그 명령에 둔다.  문자열 본문의 `again` 이 그 모양이다(초인종이 울렸으면 경계로 나가 IRQ 를 받고 같은 명령으로 돌아온다).
 *   그래서 런 헬퍼는 ① 원소 수를 «남은 예산 ÷ 원소 비용» 으로 자르고(최소 1) ② 예산이 바닥났으면 초인종을 세운다.
 *   안 그러면 큰 REP 하나(디스크 INSW · VGA 채우기)가 페이지마다 되돌며 마감을 수 ms 넘긴다.  `extra_ns` = 원소마다 붙는 버스 시간 (포트) · `extra_cyc` = 장치 런의 버스 사이클. */
UINT64 jit_pace_rep_cap(jit_cpu_t *c, UINT32 ev, UINT32 extra_ns, UINT32 extra_cyc, UINT64 cx)
{
    /* ★§xcount — 정확 계수가 무장된 판(JIT_RECORD/REPLAY · 예산 · TRAP gcount)에서는 자르지 않는다.  REP 는 조각마다 명령
     *   하나로 세는데 예산은 벽시계에서 오므로, 자르면 벽시계가 gcount 에 섞여 재생이 갈린다 (실측 2026-11-08: POST 의
     *   `rep stos` 에서 gcount 3908 부터 갈림).  대가 = 그런 판에서 큰 REP 하나만큼 마감이 늦을 수 있다. */
#ifdef _WIN32
    if (g_gt_hyb) { extern INT64 osa_wheel_watch(void); (void)osa_wheel_watch(); }   /* §wheel-vcpu — a long REP (LFB) passes here once a page */
#endif
    if (!jit_pace_paced() || g_xcount_on) return cx;
    /* ★`again` 의 되돌기마다 런 헬퍼가 먼저 불린다 — 장치가 런을 사양해 원소 경로로 가는 REP(Cirrus BIOS 의 `rep stosw`)
     *   는 원소를 낸 코드의 직행 썽크가 청구해 C 를 안 거친다.  그래서 «여기» 서 바닥을 보고 초인종을 세운다: 이번 원소 뒤의
     *   `again` 이 경계로 나간다 (실측 2026-10-10: 그 REP 가 페이서 구간마다 원소 ~3800 개 · 지각 ~1 ms). */
    if (c->cyc_left <= 0) { timer_hw_ring_doorbell(); return 1u; }
    if (cx <= 1u) return cx;
    {   UINT64 per = (UINT64)cpu_timing_event((cpu_timing_ev_t)ev) + (UINT64)extra_ns * cpu_pace_mhz() / 1000u + extra_cyc;   /* §io-ns — jit_pace_ns 와 같은 환산 */
        if ((UINT64)c->cyc_left >= cx * per) return cx;   /* §rep-cap-div (12-11 · J2) — 예산이 런 전체를 덮으면 나눗셈 없이 (같은 답) */
        UINT64 n = (c->cyc_left > 0) ? (UINT64)c->cyc_left / (per ? per : 1u) : 0u;
        if (!n) n = 1u;
        return n < cx ? n : cx; }
}
void jit_pace_rep_end(jit_cpu_t *c)
{
    if (jit_pace_paced() && c->cyc_left <= 0) timer_hw_ring_doorbell();
}
/* ★§io-ns — 포트 접근의 버스 시간은 게스트 시간 ns 그대로다: 실기의 ISA 접근은 CPU 가 얼마나 빠르든 ~1 µs 다 (DOSBox 도 IO
 *   지연을 시간으로 둔다).  그래서 «지금 G 가 흐르는 클럭» (`cpu_pace_mhz` — 실시간 = 모델 클럭 · max = 조정기 클럭) 으로
 *   사이클로 바꾼다.  예전엔 모델 클럭으로 바꿔 max 의 높은 클럭에서 같은 접근이 게스트 시간으로 수 배 짧아졌다 — Volfied 의
 *   OPL 쓰기 대기 (PIT CH2 를 읽어 그 값을 다시 싣는 루프) 가 2800 MHz 에서 바퀴당 107 ns 라 PIT 가 한 틱도 안 흘러 영영
 *   못 끝났다 (스피커는 그동안 켜진 채 · 2026-11-19).  조정기는 예전과 같은 값을 보도록 모델 클럭 기준을 넘는 몫을
 *   `g_pace_io_extra` 에 모아 뺀다 — 안 빼면 클럭이 오를수록 같은 ns 가 더 많은 사이클이 돼 처리량이 부풀고 클럭이 또 오른다
 *   (DESIGN-PACER §11 기각안 ③ 의 되먹임). */
void jit_pace_ns(jit_cpu_t *c, UINT64 ns)
{
    if (g_pace_on) {
        UINT64 v = ns * (UINT64)cpu_pace_mhz() / 1000u;
        g_pace_io_extra += (INT64)v - (INT64)(ns * (UINT64)cpu_clock()->mhz / 1000u);
        c->cyc_left -= (INT64)v; g_pace_cat[2] += v;
    }
}
/* ★§win-fallback — 패치된 창 자리의 공용 스텁 (mmu.c `win_patch_site`).  창이 «영구» 로 못 받는 자리(장치 · 코드 페이지 쓰기 ·
 *   쓰기 금지 · 못 붙이는 백킹)는 첫 폴트에서 꼬리(자리 nop8 머리)를 `call rel32 스텁` 으로 고친다 (`win_fault_kind`).  옛 스텁은
 *   착지로만 뛰었다 — 그런데 패치는 되돌릴 수 없어서, 나중에 그 페이지가 평범한 쓰기 가능 RAM 이 돼도(SMC 로 블록이 죽어 보호가
 *   풀리는 등) 그 자리는 매번 착지 → 일반 길 → C 잎(`leaf_ram_put`)으로 갔다 (v86 addcopy16 8 배 — 2026-10-03 실측: 잎에 오는
 *   항목이 region 0 · fast R|W · 쓰기 태그 = 페이지).  이 스텁은 TLB 꼬리와 같은 판정을 한다: 세그 게이트 · 걸침(w ≤ 16 보수) ·
 *   항목 태그 = 이 페이지 → RSI = 호스트 포인터 − GS base 로 «call 다음» 에 `ret` 한다 (그 뒤는 nop(옛 pop rcx) → 폴트 자리
 *   명령 — gs:[rsi] 가 그 호스트 포인터를 짚는다 (§win-frag) · 게스트 RCX 는 스텁이 되돌린다).  아니면 착지 (장치 DEV 태그는 착지의 장치 직행 — 기준과 같다).
 *   그래서 창을 못 쓰는 자리라도 기준(TLB 꼬리)과 같은 길이다.  플래그 무관 명령만 (rorx · shlx/shrx · lea · not · jrcxz).
 *   벌 = 쓰기(2) × CPL3(2) — 고르는 태그만 다르다.  들어올 때: [rsp] = 반환(자리+12) · [rsp+8] = 게스트 RCX ·
 *   RDI = 착지 · RSI = lin | 게이트<<32.  쓰는 것: RCX · RDI · R11 · (RAX 는 쌓아 두고 쓴다). */
UINT8 *g_win_bail2[8], *g_win_bail2np[8];   /* 4..7 = §zdw 판 (ZD 창에서 고친 자리 — 하한 표시 서두 + 같은 스텁) */
static UINT8 *g_x87_land[16];                     /* §x87-land — x87/SIMD 창 자리의 공용 착지 (아래 `jit_build_win_bail_stubs` 가 굽는다) */
static UINT8 *g_x87_fix[16][2];                   /* §x87-land — 고친 자리의 스텁 ([v][np]) — nop8 머리의 `call` 이 부른다 */
UINT64 g_x87_land_n, g_x87_fix_n;
/* §x87-land — VM 안 창 폴트가 x87/SIMD 창 자리(fp-site `xmem`)면 공용 착지로 넘긴다.  우리 사정 폴트(`ours`)면 nop8 머리를 고침 스텁
 *   `call` 로 바꿔 낀다 — 다음부터는 폴트 없이 착지로 간다 (gs 접두는 그대로: 착지가 `RSI = 포인터 − GS base` 로 돌려준다).
 *   1 = 넘겼다 (mmu.c `win_vm_fault`). */
static BOOLEAN jit_stub_on(void);
int jit_x87_win_fault(UINT64 *rip, UINT64 *rdi, UINT64 *r11, int ours)
{
    const jit_block_t *b;
    const jit_fpsite_t *fs; unsigned i;
    if (!g_x87_land[0] || !g_jit_active_c || !(b = jit_cur_block())) return 0;
    if (*rip < (UINT64)(UINTN)b->fn || *rip >= (UINT64)(UINTN)b->fn + b->code_len) return 0;
    fs = jit_block_fps(b);
    for (i = 0; i < b->nfps; i++) if ((UINT64)(UINTN)b->fn + fs[i].off == *rip) break;
    if (i == b->nfps || !fs[i].xmem) return 0;
    if (ours && jit_stub_on()) {                               /* 바꿔 끼우기 — nop8 머리 = `call 고침 스텁` */
        const unsigned np_ = (fs[i].xwf & 0x80u) ? 1u : 0u;
        UINT8 *t_ = (UINT8 *)(UINTN)*rip - (np_ ? 0u : 1u) - 8u;                 /* nop8 머리 */
        const INT64 rel_ = (INT64)(UINTN)g_x87_fix[fs[i].xwf & 15u][np_] - (INT64)(UINTN)(t_ + 5);
        if (rel_ == (INT64)(INT32)rel_ && t_[0] == 0x0Fu) {
            UINT8 c_[5]; c_[0] = 0xE8u; __builtin_memcpy(c_ + 1, &(INT32){ (INT32)rel_ }, 4);
            __builtin_memcpy(t_, c_, 5u);
            g_x87_fix_n++; }
    }
    *r11 = *rip; *rdi = (UINT64)(UINTN)&fs[i]; *rip = (UINT64)(UINTN)g_x87_land[fs[i].xwf & 15u];
    g_x87_land_n++;
    return 1;
}
/* §win-land — 물러서기 스텁 입구: 자리 nop8 머리의 `call rel32` 가 남긴 반환 주소 = nop8 + 5 (착지 rel24 머리).  돌아갈 곳을 nop8 끝
 *   (+3 — pop rcx 였던 nop · 본문)으로 고치고 착지(nop8 끝 + rel24)를 쌓는다 — 옛 입구의 `push rdi` 와 같은 모양 ([rsp] = 착지 ·
 *   [rsp+8] = 반환).  느린 길이다: 플래그는 괄호(pushfq) 안 · RDI 는 스크래치 (옛 규약에선 착지가 실려 왔다). */
static void jit_win_bail2_land(jit_emit_t *e)
{
    je_push_reg(e, JR_RAX);
    je_u8(e, 0x9C);                                                                         /* pushfq */
    je_u8(e, 0x48); je_u8(e, 0x8B); je_u8(e, 0x44); je_u8(e, 0x24); je_u8(e, 0x10);       /* mov rax,[rsp+16] = 반환 (nop8+5) */
    je_u8(e, 0x8B); je_u8(e, 0x78); je_u8(e, 0xFF);                                       /* mov edi,[rax-1] = wfa | rel24<<8 */
    je_u8(e, 0xC1); je_u8(e, 0xFF); je_u8(e, 0x08);                                       /* sar edi,8 — rel24 (부호) */
    je_u8(e, 0x48); je_u8(e, 0x63); je_u8(e, 0xFF);                                       /* movsxd rdi,edi */
    je_u8(e, 0x48); je_u8(e, 0x8D); je_u8(e, 0x40); je_u8(e, 0x03);                       /* lea rax,[rax+3] = nop8 끝 */
    je_u8(e, 0x48); je_u8(e, 0x89); je_u8(e, 0x44); je_u8(e, 0x24); je_u8(e, 0x10);       /* mov [rsp+16],rax — 반환 → nop8 끝 */
    je_u8(e, 0x48); je_u8(e, 0x8D); je_u8(e, 0x3C); je_u8(e, 0x38);                       /* lea rdi,[rax+rdi] = 착지 */
    je_u8(e, 0x9D);                                                                         /* popfq */
    je_pop_reg(e, JR_RAX);
    je_push_reg(e, JR_RDI);                                                                 /* [rsp] = 착지 */
}
static void stub_x87_jmp(jit_emit_t *e, const UINT8 *to)
{
    const INT64 rel = (INT64)(UINTN)to - (INT64)(UINTN)(e->buf + e->len + 5u);
    je_u8(e, 0xE9); je_u32(e, (UINT32)(INT32)rel);
}
static void jit_build_win_bail_stubs(void)
{
    const unsigned LN = (unsigned)__builtin_ctz(TLB_N);
    UINT8 *page;
    if (!g_win_on) return;
    page = jit_arena_resident_page();             /* `call rel32` 가 닿고 아레나 리셋이 안 덮는 자리 */
    if (!page) { serial_printf("[jit] §win-fallback: RWX 페이지 없음 — 패치 안 함\n"); return; }
    for (unsigned v = 0; v < 4u; v++) {
        const BOOLEAN wr = (v & 2u) != 0u, cpl3 = (v & 1u) != 0u;
        const int toff = (int)(wr ? (cpl3 ? offsetof(tlb_ent_t, tag_wu) : offsetof(tlb_ent_t, tag_ws))
                                  : (cpl3 ? offsetof(tlb_ent_t, tag_ru) : offsetof(tlb_ent_t, tag_rs)));
        jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
        e.buf = page + v * 256u; e.cap = 256u;
        UINT32 slow[3], slowe; int ns = 0;
        jit_win_bail2_land(&e);                                                    /* [rsp] = 착지 (§win-land — 반환 주소에서) */
        je_push_reg(&e, JR_RAX);
        jx_open(&e);                                                               /* §stub-a — A 판 괄호 (출구마다 푼다) */
        /* 세그 게이트 (RSI 상위) */
        ja_hi_part(&e, JR_RCX, JR_RSI, JR_RCX);
        slow[ns++] = jx_out_if_rcx(&e);
        /* 걸침 — (lin + 15) 와 lin 의 페이지가 같아야 (w ≤ 16) */
        je_u8(&e, 0x8D); je_u8(&e, 0x46); je_u8(&e, 0x0F);                         /* lea eax,[rsi+15] */
        jx_cnt(&e, JR_RCX, 12u);
        jx_shx(&e, 5u, 4u, JR_RAX, JR_RAX, 12u, JR_RCX);
        jx_shx(&e, 5u, 4u, JR_RDI, JR_RSI, 12u, JR_RCX);
        je_not(&e, 4u, JR_RDI);
        je_lea_bi(&e, 4u, JR_RCX, JR_RAX, JR_RDI, 1);                              /* ecx = P15 − P0 */
        slow[ns++] = jx_out_if_rcx(&e);
        /* 항목 — rdi = &g_tlb[eax & (N−1)] */
        jx_tlb_off_pg(&e, JR_RDI, JR_RAX);   /* §tlb-hash */
        je_load_abs64(&e, JR_RCX, (UINT64)(UINTN)&g_tlb_base); je_lea_bi(&e, 8u, JR_RDI, JR_RDI, JR_RCX, 0);
        /* 태그 = 이 페이지 (NONE·DEV 는 하위 비트가 서서 안 맞는다) */
        jx_shift_i(&e, 4u, 4u, JR_RAX, JR_RAX, 12u, JR_RCX);                       /* eax = 페이지 주소 */
        je_load_d(&e, JR_RCX, 4u, JR_RDI, toff);
        je_not(&e, 4u, JR_RCX);
        je_lea_bi(&e, 4u, JR_RCX, JR_RAX, JR_RCX, 1);                              /* ecx = P − 태그 */
        slowe = jx_out_if_rcx(&e);
        /* 맞았다 — RSI = hostpg + (lin & 0xFFF) · 본문으로 */
        jx_cnt(&e, JR_RCX, 20u); jx_shx(&e, 4u, 4u, JR_RAX, JR_RSI, 20u, JR_RCX); jx_shx(&e, 5u, 4u, JR_RAX, JR_RAX, 20u, JR_RCX);
        jx_close(&e);
        je_load_d(&e, JR_RSI, 8u, JR_RDI, (int)offsetof(tlb_ent_t, hostpg));
        je_lea_bi(&e, 8u, JR_RSI, JR_RSI, JR_RAX, 0);
        je_pop_reg(&e, JR_RAX);                                                    /* 폴트 자리 명령은 패치가 ds 로 바꿨다 — RSI = 호스트 포인터 그대로 */
        je_u8(&e, 0x48); je_u8(&e, 0x8D); je_u8(&e, 0x64); je_u8(&e, 0x24); je_u8(&e, 0x08);   /* lea rsp,[rsp+8] (착지 버림) → [rsp] = 반환 · [rsp+8] = 게스트 RCX */
        je_u8(&e, 0x48); je_u8(&e, 0x8B); je_u8(&e, 0x4C); je_u8(&e, 0x24); je_u8(&e, 0x08);   /* mov rcx,[rsp+8] = 게스트 RCX */
        je_u8(&e, 0x8F); je_u8(&e, 0x04); je_u8(&e, 0x24);                                      /* pop qword [rsp] — 반환을 RCX 칸으로 (R11 을 안 깬다: push 의 값) */
        je_u8(&e, 0xC3);                                                           /* ret → call 다음 (nop 다음 본문) — RSB 짝이 맞는다 */
        /* 느린 길 — 항목을 lin 으로 다시 (게이트·걸침 출구) */
        for (int i = 0; i < ns; i++) je_patch_fwd(&e, slow[i]);
        jx_open(&e); jx_tlb_off_lin(&e, JR_RDI, JR_RSI); jx_close(&e);            /* §tlb-hash */
        je_load_abs64(&e, JR_RCX, (UINT64)(UINTN)&g_tlb_base); je_lea_bi(&e, 8u, JR_RDI, JR_RDI, JR_RCX, 0);
        je_patch_fwd(&e, slowe);
        je_pop_reg(&e, JR_RAX);
        je_u8(&e, 0x48); je_u8(&e, 0x8B); je_u8(&e, 0x0C); je_u8(&e, 0x24);         /* mov rcx,[rsp] = 착지 */
        je_u8(&e, 0x48); je_u8(&e, 0x8D); je_u8(&e, 0x64); je_u8(&e, 0x24); je_u8(&e, 0x08);   /* lea rsp,[rsp+8] — [rsp] = 반환 */
        je_u8(&e, 0x48); je_u8(&e, 0x89); je_u8(&e, 0x0C); je_u8(&e, 0x24);         /* mov [rsp],rcx — 반환 칸 = 착지 */
        je_u8(&e, 0xC3);                                                           /* ret → 착지 ([rsp] = 게스트 RCX) — 한 번 빗나가도 RSB 짝은 맞다 */
        if (e.overflow) jit_strict_die("§win-fallback", "스텁이 256 B 를 넘었다");
        g_win_bail2[v] = e.buf;
    }
    /* §win-np 자리의 머리 — 그 자리는 게스트 ECX 를 안 쌓았다 (RCX 가 그대로 산다).  쌓아서 위 스텁의 입구 모양
     *   ([rsp] = 반환 · [rsp+8] = 게스트 RCX) 을 만든 뒤 넘어간다.  플래그 불변 · 스크래치 없음 (R11 = push 의 값일 수 있다). */
    for (unsigned v = 0; v < 4u; v++) {
        jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
        e.buf = page + 1024u + v * 32u; e.cap = 32u;
        je_u8(&e, 0xFF); je_u8(&e, 0x34); je_u8(&e, 0x24);                                      /* push qword [rsp] — [rsp] = [rsp+8] = 반환 */
        je_u8(&e, 0x48); je_u8(&e, 0x89); je_u8(&e, 0x4C); je_u8(&e, 0x24); je_u8(&e, 0x08);   /* mov [rsp+8],rcx */
        je_u8(&e, 0xE9); je_u32(&e, (UINT32)((INT32)(g_win_bail2[v] - (e.buf + e.len + 4u))));  /* jmp 스텁 */
        if (e.overflow) jit_strict_die("§win-fallback", "§win-np 머리가 32 B 를 넘었다");
        g_win_bail2np[v] = e.buf;
    }
    /* §zdw 판 (4..7) — 하한 표시 서두 뒤 같은 스텁으로.  np 판은 게스트 ECX 를 먼저 쌓는다 (서두가 RCX 를 깬다). */
    for (unsigned v = 0; v < 4u; v++) {
        jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
        e.buf = page + 1152u + v * 32u; e.cap = 32u;
        jit_emit_zdw_low_mark(&e);
        je_u8(&e, 0xE9); je_u32(&e, (UINT32)((INT32)(g_win_bail2[v] - (e.buf + e.len + 4u))));
        if (e.overflow) jit_strict_die("§win-fallback", "§zdw 판이 32 B 를 넘었다");
        g_win_bail2[4u + v] = e.buf;
        __builtin_memset(&e, 0, sizeof e);
        e.buf = page + 1280u + v * 48u; e.cap = 48u;
        je_u8(&e, 0xFF); je_u8(&e, 0x34); je_u8(&e, 0x24);                                      /* push qword [rsp] */
        je_u8(&e, 0x48); je_u8(&e, 0x89); je_u8(&e, 0x4C); je_u8(&e, 0x24); je_u8(&e, 0x08);   /* mov [rsp+8],rcx */
        jit_emit_zdw_low_mark(&e);
        je_u8(&e, 0xE9); je_u32(&e, (UINT32)((INT32)(g_win_bail2[v] - (e.buf + e.len + 4u))));
        if (e.overflow) jit_strict_die("§win-fallback", "§zdw np 판이 48 B 를 넘었다");
        g_win_bail2np[4u + v] = e.buf;
    }
    /* §x87-land — x87/SIMD 창 자리의 공용 착지 16 벌 (느린 스텁 색인 = wflags·2 + homes).  들어올 때: R11 = 그 op (돌아갈 곳) ·
     *   RDI = 그 op 의 fp-site 줄 · 블록 깊이 · 게스트 RCX 제자리.  나갈 때 RSI = 포인터 − GS base (gs 접두가 그대로 짚는다). */
    for (unsigned v = 0; v < 16u; v++) {
        jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
        e.buf = page + 2048u + v * 128u; e.cap = 128u;
        je_store_d(&e, JR_R11, 8, JR_BASE, JIT_STUB_DISP(stub_ret));
        je_store_d(&e, JR_RDI, 8, JR_BASE, JIT_STUB_DISP(stub_lin));
        je_flags_merge(&e, JIT_RFLAGS_DISP);                                        /* 느린 길만 칸에 앉힌다 — 스텁이 바일하면 칸이 정본 */
        je_load_d(&e, JR_RDI, 8, JR_BASE, JIT_STUB_DISP(stub_lin));
        je_load_d(&e, JR_RSI, 8, JR_RDI, JIT_FPS_P_OFF);                           /* 그릇 */
        je_u8(&e, 0x44); je_u8(&e, 0x0F); je_u8(&e, 0xB7); je_u8(&e, 0x5F); je_u8(&e, (UINT8)JIT_FPS_LEN_OFF);   /* movzx r11d, word [rdi+len] */
        je_u8(&e, 0x0F); je_u8(&e, 0xB7); je_u8(&e, 0x7F); je_u8(&e, (UINT8)JIT_FPS_K_OFF);                       /* movzx edi, word [rdi+k] */
        je_call_mem_d(&e, JR_BASE, JIT_SLOWSTUB_DISP(JIT_SLOWSTUB_X87 + v));
        je_movabs(&e, JR_RDI, (UINT64)(UINTN)&g_win_gs_cur);
        je_u8(&e, 0x48); je_u8(&e, 0x2B); je_u8(&e, 0x37);                       /* sub rsi, [rdi] */
        je_mov_rr64(&e, JR_RDI, JR_RSI);                                           /* `je_load_flags` 가 RSI 를 쓴다 */
        je_load_flags(&e, JIT_RFLAGS_DISP);
        je_mov_rr64(&e, JR_RSI, JR_RDI);
        je_u8(&e, 0xFF); je_modrm_d(&e, 4u, JR_BASE, JIT_STUB_DISP(stub_ret));   /* jmp [rbp+stub_ret] → 그 op */
        if (e.overflow) jit_strict_die("§x87-land", "착지가 128 B 를 넘었다");
        g_x87_land[v] = e.buf;
    }
    /* §x87-land — 고친 자리의 스텁 32 벌 ([v][np]): nop8 머리의 `call` 이 부른다 — [rsp] = nop8+5.  줄 = nop8 끝 + rel24 (nop8 끝 3 바이트) ·
     *   op = nop8 끝 (+1 — §win-np 가 아니면 `pop rcx` 너머, 그 pop 은 여기서 한다).  플래그는 괄호 안 (sar). */
    for (unsigned v = 0; v < 32u; v++) {
        const unsigned np_ = v & 1u;
        jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
        e.buf = page + 1152u + v * 28u; e.cap = 28u;
        je_u8(&e, 0x41); je_u8(&e, 0x5B);                                        /* pop r11 = nop8+5 */
        if (!np_) je_u8(&e, 0x59);                                                 /* pop rcx — 게스트 ECX (자리의 push 짝) */
        je_u8(&e, 0x9C);                                                           /* pushfq */
        je_u8(&e, 0x49); je_u8(&e, 0x63); je_u8(&e, 0x7B); je_u8(&e, 0xFF);       /* movsxd rdi, dword [r11-1] — wfa | rel24<<8 */
        je_u8(&e, 0x48); je_u8(&e, 0xC1); je_u8(&e, 0xFF); je_u8(&e, 0x08);       /* sar rdi, 8 */
        je_u8(&e, 0x49); je_u8(&e, 0x8D); je_u8(&e, 0x7C); je_u8(&e, 0x3B); je_u8(&e, 0x03);   /* lea rdi, [r11+rdi+3] = 줄 */
        je_u8(&e, 0x9D);                                                           /* popfq */
        je_u8(&e, 0x4D); je_u8(&e, 0x8D); je_u8(&e, 0x5B); je_u8(&e, (UINT8)(np_ ? 3u : 4u));   /* lea r11, [r11+3|4] = op */
        stub_x87_jmp(&e, g_x87_land[v >> 1]);
        if (e.overflow) jit_strict_die("§x87-land", "고침 스텁이 28 B 를 넘었다");
        g_x87_fix[v >> 1][np_] = e.buf;
    }
}
static void jit_mem_b_init(void)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    const char *ev = getenv("JIT_MEM_NEUTRAL");   /* 0 = A 판 강제 (대조용) */
    win_init();                                   /* §win0 — 링 0 VM 이 서면 창 */
    {   const char *pc_ = getenv("JIT_PACE");     /* §pacer — 1 사이클 장부 · 2 페이서 (값은 번역이 명령마다 적은 레코드에서 — §one-pass) */
        const char *pq_ = getenv("JIT_PACE_QUANT_US"), *pd_ = getenv("JIT_PACE_DEBT_US");
        if (vcpu_hybrid_boot() && !hyb_post_jit()) jit_pace_set_hybrid(TRUE);   /* §mode-g — HYBRID 부팅도 같은 JIT · G 만 시계 (D2) */
        if (!pc_ || !*pc_) {                      /* §pace-default — 기본 = max (DESIGN-PACER §11 · 사용자 11-12) · 끄려면 JIT_PACE=0 */
            const UINT8 sp_ = setup_cfg_speed(setup_cfg_get());
            g_pace_slow = cpu_speed_shift(sp_);
            pc_ = sp_ == CPU_SPEED_MAX ? "5" : "4";   /* Setup ▶ Execution Engine ▶ CPU Speed (Real-time = 4 · (auto) per machine) */
        }
        g_pace_max = (BOOLEAN)(pc_ && pc_[0] == '5');
        g_pace_on = (pc_ && (pc_[0] == '4' || pc_[0] == '5')) ? 4u : (pc_ && pc_[0] == '3') ? 3u : (pc_ && pc_[0] == '2') ? 2u : (pc_ && pc_[0] == '1') ? 1u : 0u;
        g_pace_quant_us = (pq_ && *pq_) ? (UINT32)strtoul(pq_, NULL, 0) : 20u;
        g_pace_debt_us  = (pd_ && *pd_) ? (UINT32)strtoul(pd_, NULL, 0) : 16700u;   /* §debt-frame — 한 프레임: 빠른 조각이 느린 조각의 빚을 갚을 창 */
        if (!g_pace_quant_us) g_pace_quant_us = 1u;
        if (g_pace_on) g_mmio_pace_hook = jit_pace_mmio_hook;   /* §pacer — 장치 버스 시간 (C 경로의 region_read/write · 대량 쓰기) */
        if (g_pace_on) { extern void vbe_lfb_pace_sync(void); vbe_lfb_pace_sync(); }   /* §lfb-pace — LFB 도 장치로 청구 */
        if (g_pace_on) g_je_exit_cyc = jit_pace_exit_cyc;      /* §pacer — 출구 즉치에 사이클을 굽는다 (드라이버가 표를 안 읽는다) */
        for (unsigned i_ = 0; i_ < 7u; i_++)                    /* §short-rep — proc 원소 경로의 청구 (jit_pace_ev 와 같은 값 · 모델은 앞서 골랐다) */
            g_pace_rep_neg[i_] = g_pace_on ? -(INT64)cpu_timing_event((cpu_timing_ev_t)(CPU_EV_REP_INS + i_)) : 0;
        serial_printf("[jit] §pacer: %a (JIT_PACE=%a · 퀀텀 %u us · 빚 상한 %u us)\n",
                      (UINT64)(UINTN)(g_pace_on == 4u ? (g_pace_max ? "페이서 2 안 · max (클럭 = 호스트 처리량)" : "페이서 2 안 (G = 장부)") : g_pace_on == 3u ? "검사만 (기다리지 않는다 — 비용 대조축)" : g_pace_on == 2u ? "페이서" : g_pace_on ? "사이클 장부" : "끔"), (UINT64)(UINTN)(pc_ ? pc_ : "-"),
                      (UINT64)g_pace_quant_us, (UINT64)g_pace_debt_us); }
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7u), "c"(0u));
    BOOLEAN bmi2 = (b >> 8) & 1u, avx2 = (b >> 5) & 1u;
    g_mem_b = bmi2 && avx2 && !(ev && ev[0] == '0');
    g_je_exit_rsp_disp = JIT_EXIT_RSP_DISP;       /* §exit-rsp */
    jit_build_win_bail_stubs();                   /* §win-fallback — 패치된 창 자리의 «TLB 꼬리» 물러서기 (g_mem_b 뒤 — 판마다 BMI2 자리만 갈린다) */
    g_je_exit_rsp_disp = 0;
    serial_printf("[jit] §mem-b: 앞 구멍 %a (BMI2 %d · AVX2 %d · JIT_MEM_NEUTRAL=%a)\n",
          (UINT64)(UINTN)(g_mem_b ? "B 판 (플래그 중립)" : "A 판 (pushfq 브래킷)"), (UINT64)bmi2, (UINT64)avx2,
          (UINT64)(UINTN)(ev ? ev : "-"));
}


/* §win-pg — 창 번역(g_win_xl) 안에서 TLB 꼬리로 남은 자리 (번역 시간 누적): 0 뒤집은 꼬리 아님(세그 출구 · 끔 · 되감기) ·
 *   1 뒤집었는데 창 꼴 아님 (덮지 않는 쓰기 · 여러 명령 재료) · 3 A 판(BMI2 없음).  창 자리는 g_win_sites.
 *   (g_win_cnt_off 를 세우는 곳은 지금 없다 — 늘 센다.) */
UINT64 g_win_tlbtail[4];
static BOOLEAN g_win_cnt_off;
/* 꼬리 스텐실은 시작 때 굽는 고정 바이트다 — proc 쪽 C 레시피 (jit_proc_rcp.inc) 로 굽는다 (jem 은 블록 번역의 방출 함수). */
static UINT32 jpr_tail_b(jit_emit_t *e, UINT8 w, BOOLEAN wr, BOOLEAN cpl3, UINT32 *xs, int *nxs);
static UINT32 jpr_tail_a(jit_emit_t *e, UINT8 w, BOOLEAN wr, BOOLEAN cpl3, UINT32 *xslow, int *nxslow);

static void jit_build_res_tail_b_stencils(void)
{
    static const UINT8 ws[7] = { 1, 2, 4, 6, 8, 10, 16 };   /* §xmm-r2 — 16 = SSE m128 */
    unsigned built = 0;
    for (int mg = 0; mg < 2; mg++) { g_z0_tail_build = (BOOLEAN)mg;                /* §z0-merge — 둘째 벌 */
    for (int wi = 0; wi < 7; wi++)
        for (int cp = 0; cp < 2; cp++) {
            {   jlink_frag_t *st = mg ? &g_jit_res_tail_b_rd_m[wi * 2 + cp] : &g_jit_res_tail_b_rd[wi * 2 + cp];
                jit_emit_t e = { g_jbody_buf, 0, (UINT32)sizeof g_jbody_buf, 0, 0 , 0 };
                UINT32 jd = jpr_tail_b(&e, ws[wi], FALSE, (BOOLEAN)cp, (UINT32 *)0, (int *)0);
                jbody_pack(st, &e, &jd, 1u, (const UINT32 *)0, (const UINT32 *)0);
                {   jit_emit_t r = { g_jbody_ref, 0, (UINT32)sizeof g_jbody_ref, 0, 0 , 0 };
                    UINT32 rj = jpr_tail_b(&r, ws[wi], FALSE, (BOOLEAN)cp, (UINT32 *)0, (int *)0);
                    jbody_check(st, r.len, rj, 1); }
                built += st->built ? 1u : 0u; }
            {   jlink_frag_t *so = mg ? &g_jit_res_tail_b_wo_m[wi * 2 + cp] : &g_jit_res_tail_b_wo[wi * 2 + cp];
                jit_emit_t eo = { g_jbody_buf, 0, (UINT32)sizeof g_jbody_buf, 0, 0 , 0 };
                UINT32 xs[JLINK_MAX_EXIT + 8u]; int nx = 0;
                (void)jpr_tail_b(&eo, ws[wi], TRUE, (BOOLEAN)cp, xs, &nx);
                if (nx > (int)JLINK_MAX_EXIT) jit_strict_die("B 열린 꼬리", "느린 분기가 exits 칸을 넘는다");
                jbody_pack(so, &eo, xs, (unsigned)nx, (const UINT32 *)0, (const UINT32 *)0);
                built += so->built ? 1u : 0u; }
        }
    } g_z0_tail_build = FALSE; built /= 2u;
    JLOGF("[jit] §mem-b 꼬리 스텐실: 굽음 %d/28 (w4 읽기 %d B · w4 쓰기 %d B)\n", (UINT64)built,
          (UINT64)g_jit_res_tail_b_rd[4].len, (UINT64)g_jit_res_tail_b_wo[4].len);
    if (built != 28u) jit_strict_die("B 꼬리 스텐실", "28 벌이 다 안 구워졌다");
}

static jlink_frag_t g_jit_res_tail_stencil[28];   /* w(7) × wr(2) × cpl3(2) — §tlb-tags 로 축 하나 더.  ★w=10 = x87 m80 (§x87-m80) */
static jlink_frag_t g_jit_res_tail_open[14];      /* ★§res-dup — «열린» 쓰기 꼬리: w(7) × cpl3(2).  exits = 느린 분기들 */
static UINT32 g_jit_res_site_len;                  /* §res-slow-stub — 자리 길이 (§insn-bound 가 읽는다) — 정의·굽기는 아래 */
static UINT32 g_jit_res_back_site_len;             /* §res-slow-stub — 뒤 구멍 자리 길이 (브래킷 포함) — 같이 잰다 */
static int jit_res_tail_idx(UINT8 w, BOOLEAN wr, BOOLEAN cpl3)
{
    int wi = (w == 1u) ? 0 : (w == 2u) ? 1 : (w == 4u) ? 2 : (w == 6u) ? 3 : (w == 8u) ? 4 : (w == 10u) ? 5 : (w == 16u) ? 6 : -1;
    return (wi < 0) ? -1 : (wi * 2 + (wr ? 1 : 0)) * 2 + (cpl3 ? 1 : 0);
}
static void jit_build_res_tail_stencils(void)
{
    static const UINT8 ws[7] = { 1, 2, 4, 6, 8, 10, 16 };   /* ★16 = SSE m128 (§xmm-r2) · ★10 = x87 m80 (FLD/FSTP tword · FBLD/FBSTP) — 꼬리는 폭에 무관한 모양이다 */
    unsigned built = 0;
    for (int wi = 0; wi < 7; wi++)
        for (int wr = 0; wr < 2; wr++)
        for (int cp = 0; cp < 2; cp++) {
            jlink_frag_t *st = &g_jit_res_tail_stencil[(wi * 2 + wr) * 2 + cp];
            jit_emit_t e = { g_jbody_buf, 0, (UINT32)sizeof g_jbody_buf, 0, 0 , 0 };
            UINT32 jd;
            jd = jpr_tail_a(&e, ws[wi], (BOOLEAN)wr, (BOOLEAN)cp, (UINT32 *)0, (int *)0);
            jbody_pack(st, &e, &jd, 1u, (const UINT32 *)0, (const UINT32 *)0);
            {   jit_emit_t r = { g_jbody_ref, 0, (UINT32)sizeof g_jbody_ref, 0, 0 , 0 };
                UINT32 rj;
                rj = jpr_tail_a(&r, ws[wi], (BOOLEAN)wr, (BOOLEAN)cp, (UINT32 *)0, (int *)0);
                jbody_check(st, r.len, rj, 1); }
            built += st->built ? 1u : 0u;
            if (wr) {
                /* ★§res-dup — 같은 축의 «열린» 쓰기 꼬리.  exits = 느린 분기 전부 (≤ 5, mem-stat 이면 스텁의 jmp). */
                jlink_frag_t *so = &g_jit_res_tail_open[wi * 2 + cp];
                jit_emit_t eo = { g_jbody_buf, 0, (UINT32)sizeof g_jbody_buf, 0, 0 , 0 };
                UINT32 xs[JLINK_MAX_EXIT + 8u]; int nx = 0;
                (void)jpr_tail_a(&eo, ws[wi], TRUE, (BOOLEAN)cp, xs, &nx);
                if (nx > (int)JLINK_MAX_EXIT) jit_strict_die("잔류 열린 꼬리", "느린 분기가 exits 칸을 넘는다");
                jbody_pack(so, &eo, xs, (unsigned)nx, (const UINT32 *)0, (const UINT32 *)0);
                built += so->built ? 1u : 0u;
            }
        }
    JLOGF("[jit] res-tail stencils: 굽음 %d/42 (w1 r/w %d/%d B · w4 r/w %d/%d B — supervisor)\n", (UINT64)built,
          (UINT64)g_jit_res_tail_stencil[0].len, (UINT64)g_jit_res_tail_stencil[2].len,
          (UINT64)g_jit_res_tail_stencil[8].len, (UINT64)g_jit_res_tail_stencil[10].len);
    if (built != 42u) jit_strict_die("잔류 꼬리 스텐실", "42 벌(닫힘 28 + 열림 14)이 다 안 구워졌다");   /* §strict — 스텐실 없이는 안 간다 */
    jit_build_res_tail_b_stencils();   /* §mem-b — B 판 24 벌 (A 와 같이 다시 굽는다) */
}
/* ★§res-dup — 열린 쓰기 꼬리 놓기: exits(느린 분기 자리)를 호출처 배열에 «최종 절대 자리» 로 돌려준다. */
static void jit_emit_res_tail_open(jit_emit_t *e, UINT8 w, UINT32 *xslow, int *nxslow)
{
    int wi = (w == 1u) ? 0 : (w == 2u) ? 1 : (w == 4u) ? 2 : (w == 6u) ? 3 : (w == 8u) ? 4 : (w == 10u) ? 5 : (w == 16u) ? 6 : -1;
    int i = (wi < 0) ? -1 : wi * 2 + (((g_xlate_mode & JIT_MODE_CPL3) != 0u) ? 1 : 0);
    jlink_host_t H;
    UINT32 ex[JLINK_MAX_EXIT]; int n = 0;
    if (i < 0 || !g_jit_res_tail_open[i].built) jit_strict_die("잔류 열린 꼬리 놓기", "스텐실이 없다");
    __builtin_memset(&H, 0, sizeof H);
    H.exits = ex; H.nexits = &n;
    if (!jlink_place(e, &g_jit_res_tail_open[i], &H, 0u)) jit_strict_die("잔류 열린 꼬리 놓기", g_jlink_place_why ? g_jlink_place_why : "-");
    for (int q = 0; q < n; q++) xslow[(*nxslow)++] = ex[q];
}
/* 놓기 — 스텐실 memcpy + 구멍(exits→slow 는 호출자가 잇는다·blk-const·jdone).  live 폴백 없음(§strict).
 * ★«가득» 분기가 없다 — §insn-bound 가 명령 시작에서 자리를 보장한다.  못 놓으면 상한이 틀린 것이라 죽는다. */
static UINT32 jit_emit_res_tail(jit_emit_t *e, UINT8 w, BOOLEAN wr)
{
    int i = jit_res_tail_idx(w, wr, (g_xlate_mode & JIT_MODE_CPL3) != 0u);   /* §tlb-tags — user/supervisor 는 번역 시간 상수 */
    UINT32 jd = 0;
    if (i < 0 || !g_jit_res_tail_stencil[i].built || !jbody_place(e, &g_jit_res_tail_stencil[i], 0u, 0u, &jd)) {
        static char why_[96];
        snprintf(why_, sizeof why_, "w=%u wr=%u idx=%d len=%u cap=%u why=%s", (unsigned)w, (unsigned)wr, i,
                 (unsigned)e->len, (unsigned)e->cap, g_jlink_place_why ? g_jlink_place_why : "-");
        jit_strict_die("잔류 꼬리 스텐실 놓기", why_);
    }
    return jd;
}

/* ── ★★§insn-bound — 「명령 하나의 번역이 최대 몇 바이트인가」를 카탈로그에서 유도한다 (2026-09-17, 사용자 결정) ──
 *
 * 번역 루프는 명령 «시작» 에서 상한(`g_insn_bound_hand`)을 본다.  안 들어가면 시도 없이 블록을 끊는다 (JEND_ARENA).
 * 그 뒤 emitter 들은 자리를 가정한다 — `je_u8` 의 overflow 표식은 «안전망» 이 되고, 걸리면 «상한이 틀렸다»
 * 는 뜻이라 §strict 로 죽는다.
 * ★상한은 손으로 안 적는다 — 부팅에 구운 카탈로그(EA 머리·꼬리·느린 팔 스텐실)의 실측 길이에서 유도한다.
 *   풀(`JIT_INSN_GLUE`)만 상수다. */
static UINT32 g_dev_site_len;                  /* §mmio-first — 장치 착지 최악 길이 (jit_insn_bound_compute 가 잰다) */
static UINT32 g_insn_bound_hand;               /* 명령 하나의 최악 — 명령 시작 검사가 쓴다 */
static UINT32 g_insn_bound_hole[JLINK_RCP_N];      /* 코드 구멍 레시피별 최악 (0..12) */
extern UINT32 g_jit_glue_extra;   /* §budget-bridge (아래 정의) */
#define JEM_INSN_ROOM 1024u   /* 명령 하나가 jem 생성 함수로 낼 수 있는 최대 — 명령 시작 검사의 바닥 */
#define JIT_INSN_GLUE (640u + g_jit_glue_extra)   /* 명령마다 붙는 풀: 집 적재 64 + 내리기 64 + 플래그 브릿지 48 + IRQ 창 96 + 그림자 정산/무장 32 + 브래킷·어댑터 96 + 여유.  + §budget-bridge 무장 시 192 */
/* ★§insn-bound guard — 코드 구멍 하나가 실제로 낸 바이트를 표와 대조한다.  표를 넘으면 표가 틀린 것이라
 *   죽는다 (조용히 캡을 밟는 길을 없앤다).  JIT_STATS 는 레시피별 실측 최대를 하트비트에 찍는다. */
static UINT32 g_hole_max[JLINK_RCP_N];
static void jlink_hole_bound_note(UINT8 recipe, UINT32 len)
{
    if (recipe >= JLINK_RCP_N) return;
    if (len > g_hole_max[recipe]) g_hole_max[recipe] = len;
    if (g_insn_bound_hole[recipe] && len > g_insn_bound_hole[recipe]) {
        static char why_[64];
        snprintf(why_, sizeof why_, "레시피 %u 가 %u B 를 냈다 (표 %u)", (unsigned)recipe, (unsigned)len, (unsigned)g_insn_bound_hole[recipe]);
        jit_strict_die("§insn-bound 구멍 표 틀림", why_);
    }
}
static UINT32 jit_emit_dev_tag_check(jit_emit_t *e, UINT8 w, BOOLEAN wr);
static void jit_emit_dev_tag_check_nf(jit_emit_t *e, UINT8 w, BOOLEAN wr, UINT32 *miss_tag, UINT32 *miss_gen);
static void jit_emit_dev_proc_call(jit_emit_t *e, const jea_t *J, UINT32 k, BOOLEAN wr, BOOLEAN flags_live, UINT8 memf);
static void jit_emit_dev_direct_get(jit_emit_t *e, const jea_t *J, BOOLEAN wr, UINT8 memf);
static void jit_insn_bound_compute(void)
{
    UINT32 ea = 0, seg = 0, tail_res = 0, acc, acc_res, stk, i;
    {   UINT8 b_[255];                                     /* EA 머리 — 모양마다 한 번 내서 잰다 (①산술 · ②③세그먼트 변환) */
        for (i = 0; i < EA_OFF_NSHAPE; i++) { const UINT32 n = ea_shape_len(EA_PART_OFF, i, b_, sizeof b_); if (n > ea) ea = n; }
        for (i = 0; i < EA_SEG_NSHAPE; i++) { const UINT32 n = ea_shape_len(EA_PART_SEG, i, b_, sizeof b_); if (n > seg) seg = n; } }
    for (i = 0; i < 28u; i++) if (g_jit_res_tail_stencil[i].len > tail_res) tail_res = g_jit_res_tail_stencil[i].len;
    /* §mem-b — B 판 꼬리·머리도 같은 자리에 선다: 둘 중 큰 쪽.  B 머리는 EA·세그를 다 품는다 (ea 항은 그대로 두어 넉넉히). */
    for (i = 0; i < 14u; i++) { if (g_jit_res_tail_b_rd[i].len > tail_res) tail_res = g_jit_res_tail_b_rd[i].len;
                                if (g_jit_res_tail_b_wo[i].len > tail_res) tail_res = g_jit_res_tail_b_wo[i].len;
                                if (g_jit_res_tail_b_rd_m[i].len > tail_res) tail_res = g_jit_res_tail_b_rd_m[i].len;   /* §z0-merge */
                                if (g_jit_res_tail_b_wo_m[i].len > tail_res) tail_res = g_jit_res_tail_b_wo_m[i].len; }
    tail_res += 16u;   /* 뒤집은 꼬리(그 자리에서 낸다)는 합친 판보다 lea·mov·shrx 만큼 길다 */
    if (g_mem_b_head_max > seg) seg = g_mem_b_head_max;
    /* ★§res-slow-stub — 접근 구멍의 상한을 «갈래별로» 센다.  잔류 갈래의 느린 팔은 자리 21 B, 뒤
     *   구멍은 자리 ≈41 B(둘 다 부팅에 한 번 내서 잰 값).
     *   ★여유(⑤ 조이기, 2026-09-18 — 레버 4·겹·x87 스텁화가 다 끝난 뒤 «한 번», 사용자 지시): 유도항 합 469 에 실측 최대
     *     r1(mem 쓰기) 581 · r8(str 쓰기) 575 (Win95 부팅 + FreeDOS) → 여유 **128** (브래킷 10 · 플래그 flush ≤ 20 · 값 이동/
     *     되읽기·strwval ≤ 16 · a16/add 마스킹 ≤ 12 · 스택 SS.D 게이트 16 …).  넘치면 `jlink_hole_bound_note` 가 죽인다
     *     (조용히 캡을 밟지 않는다) — JIT_STATS 의 「실측 구멍 최대」가 표와 나란히 찍힌다. */
    /* §mmio-first — 장치 착지(읽기 B 판이 가장 길다: pop·브래킷·검사·proc·브래킷·jmp + 일반 착지의 pop·브래킷 한 벌 더).
     *   부팅에 한 번 내서 잰다 (mem-stat 스텁 포함 — 그 노브도 부팅에 정해진다). */
    {   jit_emit_t d_ = { g_jbody_buf, 0, (UINT32)sizeof g_jbody_buf, 0, 0, 0 };
        jea_t Jd; __builtin_memset(&Jd, 0, sizeof Jd); Jd.w = 4u; Jd.seg = VM_SEG_DS;
        UINT8 sv = g_xlate_mode; g_xlate_mode = JIT_MODE_PE; jit_xc_fill();
        je_u8(&d_, 0x59); je_eflags_save(&d_);
        (void)jit_emit_dev_tag_check(&d_, 4u, TRUE);
        jit_emit_dev_proc_call(&d_, &Jd, 0x7FFFFFFFu, TRUE, TRUE, 0u);
        jit_emit_dev_direct_get(&d_, &Jd, TRUE, 0u);                 /* §dev-direct — 둘 중 하나만 서지만 합으로 넉넉히 */
        /* 뒤 구멍의 직행 분기 (mov r11,[rbp+KEEP2] · test · jz · movabs · call · jmp) */
        je_load_d(&d_, JR_R11, 8, JR_BASE, JIT_PKEEP_DISP(2)); je_test_rr(&d_, 8, JR_R11, JR_R11);
        (void)je_jcc_fwd(&d_, 0x4); je_movabs(&d_, JR_R11, 0); je_call_reg(&d_, JR_R11); (void)je_jmp_fwd(&d_);
        je_store_d(&d_, JR_RSI, 8, JR_BASE, JIT_PKEEP_DISP(0)); je_store_d(&d_, JR_RDI, 8, JR_BASE, JIT_PKEEP_DISP(1));
        je_movabs(&d_, JR_RSI, 0);
        je_eflags_restore(&d_); (void)je_jmp_fwd(&d_); je_u8(&d_, 0x59); je_eflags_save(&d_);
        UINT32 old_len = d_.len;
        /* §dev-noflags — 순수 저장의 플래그 무관 착지.  옛 착지와 한 자리에 «같이» 서지 않는다 — 합이 아니라 큰 쪽이다
         *   (합으로 잡으면 상한이 블록 캡을 넘는다).  이 갈래의 한 벌 =
         *   판정 · pop · KEEP 둘 · RSI · jmp  +  뒤 구멍의 직행 분기(위와 같다)  +  일반 착지의 pop · 브래킷. */
        d_.len = 0;
        {   UINT32 m1_, m2_;
            jit_emit_dev_tag_check_nf(&d_, 4u, TRUE, &m1_, &m2_);
            je_u8(&d_, 0x59);
            je_store_d(&d_, JR_RSI, 8, JR_BASE, JIT_PKEEP_DISP(0)); je_store_d(&d_, JR_RDI, 8, JR_BASE, JIT_PKEEP_DISP(2));
            je_movabs(&d_, JR_RSI, 0); (void)je_jmp_fwd(&d_);
            je_load_d(&d_, JR_R11, 8, JR_BASE, JIT_PKEEP_DISP(2)); je_test_rr(&d_, 8, JR_R11, JR_R11);
            (void)je_jcc_fwd(&d_, 0x4); je_movabs(&d_, JR_R11, 0); je_call_reg(&d_, JR_R11); (void)je_jmp_fwd(&d_);
            je_u8(&d_, 0x59); je_eflags_save(&d_); }
        if (d_.len > old_len) old_len = d_.len;
        g_xlate_mode = sv; jit_xc_fill();
        g_dev_site_len = old_len; }
    acc = ea + seg + 16u + tail_res + g_jit_res_site_len + g_jit_res_back_site_len + g_dev_site_len + 128u;
    acc_res = acc;
    /* 스택 부류(3·4·10): EA 머리 없음, SS.D 게이트 16 — ★seg-gate 는 낸다 (`jit_emit_res_ea_head` 의 live 갈래).  잔류 갈래만
     *   있다 (집이 죽은 자리의 스택 접근은 거절).  여유 96 = 위 64 + SP 갱신(lea·lea·mov·브래킷 둘) 32.  pusha 여덟 개가 이 값으로 캡에 든다. */
    stk = 16u + seg + 16u + tail_res + g_jit_res_site_len + g_jit_res_back_site_len + g_dev_site_len + 96u;
    for (i = 0; i < JLINK_RCP_N; i++) g_insn_bound_hole[i] = acc;      /* 모르는 레시피 = 접근 하나로 본다 */
    /* mem 재료 구멍 (잔류) — 앞 판정 + 재료 사본(빠른 길 + gs · join · 착지) + 쓰기 착지 288 (jmp 5 + 착지 16 + 자리 22 + join 분기 ≈ 23 +
     *   브래킷 닫기 ×2 + §mmio-first 장치 착지) — 커밋 몫은 acc 가 품는다 */
    g_insn_bound_hole[0]  = acc + 3u * JLINK_MAT_MAX + 8u + 288u;
    {   UINT8 b_[256]; jit_emit_t r_; UINT32 m_ = 0, f_, h_;   /* smc 지연 bail — 플래그 산 판/아닌 판 × 집 산/죽음 (죽으면 나가기에 reload-8) 을 다 내서 잰다 */
        for (f_ = 0; f_ < 2u; f_++) for (h_ = 0; h_ < 2u; h_++) {
            __builtin_memset(&r_, 0, sizeof r_); r_.buf = b_; r_.cap = (UINT32)sizeof b_; r_.homes_live = (UINT8)h_;
            if (f_) jb_bail_if_selfmod_live(&r_, 0xFFFFu);
            else    je_bail_if_selfmod(&r_, 0xFFFFu, (UINT64)(UINTN)&g_selfmod_hit);
            if (r_.len > m_) m_ = r_.len; }
        g_insn_bound_hole[2] = m_ > 64u ? m_ : 64u; }
    g_insn_bound_hole[3]  = stk;            /* 스택 읽기 — EA 머리 없음 (SS.D 게이트 + seg-gate + 꼬리 + 자리) */
    g_insn_bound_hole[4]  = stk;            /* 스택 쓰기 — 앞 구멍 + 뒤 구멍 + SP 갱신 */
    g_insn_bound_hole[5]  = 48u;            /* lea */
    g_insn_bound_hole[13] = 64u;            /* lin_addr — lea 48 + base 적재 7 + lea 4 (§invlpg-lin) */
    g_insn_bound_hole[6]  = 64u;            /* sp_undo */
    g_insn_bound_hole[7]  = acc;            /* str 원소 읽기 — §문㉠ 이후 인라인 EA + 접근 (레시피 0 과 같은 길) */
    g_insn_bound_hole[8]  = acc;            /* str 원소 쓰기 */
    g_insn_bound_hole[9]  = acc_res + 2u * JLINK_MAT_MAX + 8u;        /* x87 포인터 — 파일 EA 머리 + seg + 잔류 꼬리 + 스텁 자리 27 + mov 3 + 정렬 검사 30 (②④ 뒤; 실측 최대 57) */
    g_insn_bound_hole[10] = stk;            /* bp_read — 스택 읽기와 같은 기구 */
    g_insn_bound_hole[12] = 160u;           /* x87_wb — 쓰기 폼: ECX 대피·예약 적재·jrcxz·movabs·call · 자기 블록 표식이면 병합·k·나가기 (집 내리기) · 되돌림 · 읽기 폼 0 */
    /* 명령 하나: 접근 하나 + x87 겹 여유 + 풀. */
    g_insn_bound_hand = acc + 256u + JIT_INSN_GLUE;
    /* ★jem 생성 함수는 칸을 안 본다 (tools/jemgen.py) — 명령 시작의 이 검사 하나가 jem 방출의 자리를 보증한다.
     *   한 명령이 jem 으로 내는 바이트는 `JEM_INSN_ROOM` 안이다. */
    if (g_insn_bound_hand < JEM_INSN_ROOM) g_insn_bound_hand = JEM_INSN_ROOM;
    JLOGF("[jit] §insn-bound: 손경로 %d B · 구멍(접근) %d = 잔류 %d: EA %d+%d 꼬리 %d 자리 %d+%d · 스택 %d · x87 %d · 풀 %d\n",
          (UINT64)g_insn_bound_hand, (UINT64)acc, (UINT64)acc_res, (UINT64)ea, (UINT64)seg, (UINT64)tail_res,
          (UINT64)g_jit_res_site_len, (UINT64)g_jit_res_back_site_len,
          (UINT64)stk, (UINT64)g_insn_bound_hole[9],
          (UINT64)JIT_INSN_GLUE);
}

/* §mem-stat — 느린 겹 입구에서 «이유» 를 확정한다.  자리 스텁이 적은 `g_ms_last` 가 MS_TAG 면 TLB 항목을 다시 봐
 *   미스 · 장치/ROM · A/D · 권한 · 걸침 · 4M 으로 가른다 (꼬리의 태그 비교 하나에 접혀 있던 여섯).  «마지막 이유» 는
 *   소비 뒤 지운다 — 스텁 없이 온 입구(비잔류·x87)는 안 센다. */
/* §mem-stat — 느린 길에 든 «이유» 를 잎 입구에서 센다 (⑤ 뒤 유일한 자리: 옛 C 입구가 사라졌다).  `g_ms_last` 는
 * 꼬리의 이유 스텁이 적는다; 태그 비교(MS_TAG)는 TLB 항목을 다시 봐 가른다 — 잎 «앞» 이라 항목은 아직 채우기 전이다. */
static void mem_stat_note_lin(jit_cpu_t *c, UINT32 lin, UINT32 w, BOOLEAN wr)
{
    UINT8 why = g_ms_last;
    (void)c;
    if (why == 0xFFu) return;
    g_ms_last = 0xFFu;
    if (why == MS_TAG) {
        UINT32 pg   = lin >> 12, last = (UINT32)(lin + w - 1u) >> 12;
        const tlb_ent_t *t = &g_tlb[TLB_IDX(pg)];
        if (pg != last)                                  why = MS_CROSS;
        else if (!t->valid)                              why = MS_MISS;            /* 빈 항목 — 비우기 뒤(cold) */
        else if (t->tag != pg) { extern BOOLEAN tlb_victim_has(UINT32);
                                                         why = tlb_victim_has(pg) ? MS_MISS_VICTIM : MS_MISS_CONFLICT; }   /* 직접 사상 충돌 — 희생자가 받으면 싼 미스 */
        else if (t->large)                               why = MS_LARGE;
        else if (!(t->fast & (wr ? TLB_FAST_W : TLB_FAST_R))) {
            UINT32 fr = t->frame >> 16; int i;
            why = MS_DEV;
            for (i = 0; i < MS_FRAMES; i++) {
                if (g_ms_dev[i].n[0] + g_ms_dev[i].n[1] == 0) { g_ms_dev[i].frame = fr; }
                if (g_ms_dev[i].frame == fr) { g_ms_dev[i].n[wr ? 1 : 0]++; break; }
            }
        }
        else if (!t->accessed || (wr && !t->dirty))      why = MS_AD;
        else                                             why = MS_PERM;
    }
    if (why < MS_N) g_ms_why[wr ? 1 : 0][why]++;
}

/* ── §stub-page — 아레나 밖 RWX 페이지: x87 포인터 스텁(§x87-slow-stub) · 겹 스텁(§call-stub) · §proc 루틴 ──────
 *
 * ★잔류 느린 길은 proc `mem_get` / `mem_put_front` / `mem_put_back`(§proc)이 맡는다.  자리 규약: 브래킷 하나 안에서
 *   `mov edi,k ; movabs r11,proc ; call [rbp+셸]`, 제어는 `ret` 로 자리 뒤에 돌아오고 폴트만 bail 로 블록을 떠난다.
 *   표는 `jit_vcpu_bind_stubs` 가 `jit_run` 마다 채운다 (블록은 위치 무관이라 `[rbp+disp32]` 간접).
 * ═══════════════════════════════════════════════════════════════════════════════════════════════════ */
static UINT8  *g_jit_stub_page;                 /* RWX (예약 안 · §stub-near) — x87 스텁 16 벌 + 겹 스텁 (§call-stub) + §proc 루틴 */
static UINT8  *g_jit_slow_stub[JIT_SLOWSTUB_N]; /* 색인 = `JIT_SLOWSTUB_X87 + wflags*2 + homes` */
static UINT32  g_jit_slow_stub_len[JIT_SLOWSTUB_N];
static UINT8  *g_jit_call_stub[JIT_CALLSTUB_N]; /* §call-stub — 색인 = JSTUB_IDX(JSTUB_<헬퍼>_<RET>, homes) */
static UINT32  g_jit_call_stub_len[JIT_CALLSTUB_N];
#define JIT_STUB_PAGES 128u   /* §proc: mem_get 120 + put_front 120 + put_back 120 벌 (폭 5 × 세그 6 × 축 2 × pe 2) + x87 16 + 겹 스텁 */
static void je_raise_fault(jit_emit_t *e, UINT8 vec, INT32 err);   /* jit_link_host.inc (아래) */

/* ── ★★§call-stub — 블록 안 겹(C 호출)의 «공용 스텁» (2026-09-18, 사용자 결정 A) ──────────────────
 *
 * 겹 자리의 몸(flush-8 · rdi=c · 인자 · movabs+call · 판정 · bail 꼬리 · reload-8)은
 * 자리마다 같은 바이트라 여기로 — 목록은 `jit_stubs.inc`(헬퍼 × ret), 축 하나 더
 * homes(진입 때 집이 살아 있나 — 살아 있으면 flush/reload, 죽어 있으면 파일이 이미 정본).
 *
 *     자리:  [인자 → RSI · R11 · R10 · R8 · R9]     ← 집(RAX/RCX/RDX)이 아닌 스크래치만 (레버 4 와 같은 이유)
 *            mov  edi, k                               ← ksite 구멍 (VALUE 는 없다)
 *            call [rbp + JIT_CALLSTUB_DISP(i)]
 *     몸:    sub rsp,8 ; [homes] flush-8 ; ebx = edi(k) ; rdi = c ; rdx = r11 ; rcx = r10 ; movabs rax ; call rax
 *            VALUE: mov rsi, rax (reload-8 이 RAX 를 덮기 «앞» — 자리는 RSI 에서 받는다)
 *            BAIL/GATE/FAULT: test ; jcc ok ; [FAULT: 폴트 무장] ; add rsp,16 ; eax = ebx ; pop rbp ; ret
 *        ok: add rsp,8 ; [homes] reload-8 ; ret
 * ★진입 RSP ≡ 8 (자리는 브래킷 밖) → pad 8 로 겹을 정렬.  bail 되감기 = pad + 반환 주소.
 * ★k 는 flush «뒤» RBX 에 (집은 reload 까지 죽어 있고 콜리-세이브).  homes=0 이면 집은 원래 죽어 있다.
 * ★RDX/RCX 는 «무조건» R11/R10 에서 채운다 — 인자가 적은 헬퍼면 쓰레기가 실리지만 안 읽는다 (규약 자리에 둘 게
 *   없으니 스텁이 헬퍼마다 인자 수를 알 필요가 없다). */
JIT_ABI static UINT8 jit_helper_io_gp(jit_cpu_t *c, UINT32 port, UINT32 size);   /* 아래 (INOUT 스텁이 굽는다) */

/* ★§pacer — k 를 런타임에 받는 스텁 출구의 사이클 칸: ESI(done · 종류)에 «나온 블록»(`cur`)의 출구 표 값을 싣는다.
 *   블록 안 출구는 즉치에 굽지만(`je_exit_value_t`) 공용 스텁 몸은 블록을 모른다.  느린 길에만 있다 — 홉마다 타지 않는다.
 *   R10·R11 은 출구에서 죽은 스크래치 · 플래그도 죽어 있다 (C·드라이버가 파일을 본다).  페이서가 꺼지면 바이트 0. */
static void je_exit_cyc_dyn(jit_emit_t *e)
{
    if (!g_je_exit_cyc) return;
    je_load_d(e, JR_R11, 8, JR_BASE, JIT_CUR_DISP);                               /* r11 = 나온 블록 */
    je_load_d(e, JR_R10, 8, JR_R11, (int)offsetof(jit_block_t, fn));
    je_load_d(e, JR_R11, 4, JR_R11, (int)offsetof(jit_block_t, cyc_off));
    je_alu_rr(e, JALU_ADD, 8, JR_R10, JR_R11);                                    /* r10 = 출구 표 */
    je_mov_rr_w(e, 4, JR_R11, JR_RSI);
    je_alu_ri(e, JALU_AND, 4, JR_R11, 0x7FFu);                                    /* r11d = done */
    je_alu_ri(e, JALU_CMP, 4, JR_R11, JIT_K_RT);
    {   UINT32 rt_ = je_jcc_fwd(e, 0x4);                                          /* §prc-k — 표지 k: C 가 진짜 k 로 청구한다 */
        je_u8(e, 0x47); je_u8(e, 0x0F); je_u8(e, 0xB7); je_u8(e, 0x1C); je_u8(e, 0x5A);   /* movzx r11d, word [r10 + r11*2] */
        je_shift_ri(e, 4, 4, JR_R11, (UINT8)JIT_RET_CYC_SHIFT);
        je_alu_rr(e, JALU_OR, 4, JR_RSI, JR_R11);
        je_patch_fwd(e, rt_); }
}
/* ══ ★§xmm-res — 가드 (C 로 들어가는 자리) · 내리기 스텁 ═══════════════════════════════════════════════════════════════
 *   가드 (15 B · 레지스터 그대로 · 플래그는 깬다 — 자리가 모두 C 호출 직전):  cmp dword [rbp+XMM_RES],0 ; je +6 ; call [rbp+XMM_SPILL]
 *   내리기 스텁: pushfq · 호출자 저장 9 + rbx · RSP 16 정렬 · jit_xmm_spill_c(c = rbp, site = 가드의 반환 주소) · 되돌림 · ret.
 *   ★rbp = c 인 자리에서만 쓴다 (스텁 몸 · 장치 썽크). */
static UINT8 *g_jit_xmm_spill_stub;
BOOLEAN g_xmm_guard_on;   /* §guard-sse — 부품에 SSE 가 있을 때만 asm 가드를 굽는다 (jit_build_res_slow_stubs 가 정한다) */
static void je_xmm_guard(jit_emit_t *e)
{
    /* ★§guard-sse — SSE 없는 부품 (PII · Pentium · 486 …) 은 SSE 명령이 번역 때 #UD 라 `jit_simd_xmm_enter` 에 못 닿는다 → XMM 이
     *   상주할 일이 없고 가드는 죽은 일이다.  Doom2 timedemo (PII 머신): 장치 쓰기 썽크의 가드 한 줄이 초당 ~1600 만 번 돌아 −0.7 %. */
    if (!g_xmm_guard_on) return;
    /* ★§guard-cheap (Doom2 timedemo −0.6 % 의 원인 — perf: 장치 쓰기 썽크 몫 4.3 → 5.3 %) — 예전 꼴 `push rcx ; mov ecx,[칸] ;
     *   jrcxz ; call ; pop rcx` 의 push/pop 이 간접 호출 바로 앞에서 비쌌다.  자리는 모두 C 호출 직전이라 플래그가 죽어 있다
     *   (스텁 몸 · 장치 썽크) → 플래그를 쓰는 두 명령 (cmp+je 는 한 uop 로 붙는다) · 레지스터를 안 건드린다. */
    je_u8(e, 0x83); je_u8(e, 0xBD); je_u32(e, (UINT32)JIT_XMM_RES_DISP); je_u8(e, 0x00);   /* cmp dword [rbp + disp32], 0 */
    je_u8(e, 0x74); je_u8(e, 0x06);                                         /* je +6 */
    je_u8(e, 0xFF); je_u8(e, 0x95); je_u32(e, (UINT32)JIT_XMM_SPILL_DISP);  /* call [rbp + disp32] */
}
static UINT8 *g_jit_xmm_load_stub;   /* §sse-mem — 같은 꼴 · jit_simd_xmm_enter(c) (둘째 인수는 무시된다) */
static void jit_emit_xmm_spill_stub_fn(jit_emit_t *e, void *fn);
static void jit_emit_xmm_spill_stub(jit_emit_t *e) { jit_emit_xmm_spill_stub_fn(e, (void *)jit_xmm_spill_c); }
static void jit_emit_xmm_spill_stub_fn(jit_emit_t *e, void *fn)
{
    static const UINT8 push_[] = { 0x9C, 0x50, 0x51, 0x52, 0x56, 0x57, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, 0x53 };
    static const UINT8 pop_[]  = { 0x5B, 0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5F, 0x5E, 0x5A, 0x59, 0x58, 0x9D };
    for (unsigned i = 0; i < sizeof push_; i++) je_u8(e, push_[i]);          /* pushfq · rax rcx rdx rsi rdi r8-r11 · rbx (11 × 8) */
    je_mov_rr64(e, JR_RBX, JR_RSP);                                         /* rbx = 맞추기 전 RSP (콜리 세이브) */
    je_u8(e, 0x48); je_u8(e, 0x8B); je_u8(e, 0x74); je_u8(e, 0x24); je_u8(e, 11u * 8u);   /* mov rsi, [rsp + 88] = 가드의 반환 주소 */
    je_u8(e, 0x48); je_u8(e, 0x83); je_u8(e, 0xE4); je_u8(e, 0xF0);         /* and rsp, -16 */
    je_mov_rr64(e, JR_RDI, JR_BASE);                                        /* rdi = c */
    je_movabs(e, JR_RAX, (UINT64)(UINTN)fn);
    je_call_reg(e, JR_RAX);
    je_mov_rr64(e, JR_RSP, JR_RBX);
    for (unsigned i = 0; i < sizeof pop_; i++) je_u8(e, pop_[i]);
    je_u8(e, 0xC3);
}
static void jit_emit_call_stub_body(jit_emit_t *e, void *fn, int ret, UINT8 vec, INT32 err, BOOLEAN homes)
{
    /* ★§xmm-res — C 로 들어가기 «직전» 에 상주한 게스트 XMM 을 내린다.  안 내리는 셋 = XMM 을 안 쓰는 코드 (general-regs-only):
     *   SIMD 게이트 · SSE 진입 · SSE 퇴장 (퇴장의 되쓰기 갈래는 스스로 내린다). */
    const BOOLEAN xg = (BOOLEAN)(fn != (void *)jit_helper_simd_gate && fn != (void *)jit_simd_xmm_enter && fn != (void *)jit_simd_xmm_leave
                              && fn != (void *)jit_helper_x87_wait && fn != (void *)jit_helper_x87_clex
                              && fn != (void *)jit_helper_sse_gate_load);   /* §xmm-r3 — 스스로 내린다 */
    if (ret == JSTUB_RET_RAW) {
        /* RAW — 인자·결과 손대지 않음.  wrap 몸(집 죽음)의 value 겹만: 그래서 flush/reload 도 없다 (homes 축 무시). */
        je_sub_rsp(e, 8u);
        if (xg) je_xmm_guard(e);                                            /* §xmm-res */
        je_movabs(e, JR_RAX, (UINT64)(UINTN)fn);
        je_call_reg(e, JR_RAX);
        je_add_rsp(e, 8u);
        je_u8(e, 0xC3);
        return;
    }
    if (ret == JSTUB_RET_SEGLOAD) {
        /* 진입: [rsp] = 반환 주소 · [rsp+8] = 선택자(자리가 push) → RSP ≡ 0.  R8~R11 은 calc 지역 값 — 보존. */
        UINT32 ok;
        je_u8(e, 0x41); je_u8(e, 0x50); je_u8(e, 0x41); je_u8(e, 0x51);     /* push r8 ; push r9 */
        je_u8(e, 0x41); je_u8(e, 0x52); je_u8(e, 0x41); je_u8(e, 0x53);     /* push r10 ; push r11  (RSP ≡ 0) */
        if (homes) je_flush_homes(e);
        je_mov_rr_w(e, 4, JR_RBX, JR_RDI);                                  /* ebx = k */
        je_u8(e, 0x48); je_u8(e, 0x8B); je_u8(e, 0x54); je_u8(e, 0x24); je_u8(e, 40);   /* mov rdx, [rsp+40] = 선택자 */
        je_mov_rr64(e, JR_RDI, JR_BASE);                                    /* rdi = c · rsi = 세그먼트 번호 */
        if (xg) je_xmm_guard(e);                                            /* §xmm-res */
        je_movabs(e, JR_RAX, (UINT64)(UINTN)fn);
        je_call_reg(e, JR_RAX);
        je_u8(e, 0x85); je_u8(e, 0xC0); ok = je_jcc_fwd(e, 0x4);           /* test eax,eax ; je ok */
        je_add_rsp(e, 32u + 8u + 8u);                                       /* r8~r11 · 반환 주소 · 선택자 */
        je_mov_rr_w(e, 4, JR_RSI, JR_RBX);                                  /* esi = k (RBX 는 집 — reload 앞에 읽는다) */
        je_exit_cyc_dyn(e);
        je_exit_to_c(e, FALSE);                                             /* reload-8 ; ret → 호출자 */
        je_patch_fwd(e, ok);
        je_u8(e, 0x41); je_u8(e, 0x5B); je_u8(e, 0x41); je_u8(e, 0x5A);     /* pop r11 ; pop r10 */
        je_u8(e, 0x41); je_u8(e, 0x59); je_u8(e, 0x41); je_u8(e, 0x58);     /* pop r9 ; pop r8 */
        if (homes) je_load_homes(e);
        je_u8(e, 0xC2); je_u16(e, 8u);                                      /* ret 8 — 선택자를 걷는다 */
        return;
    }
    if (ret == JSTUB_RET_INOUT) {
        /* 진입: RSI = 포트 · R11D = 폭|in<<8|imm<<9 · R10D = next_rip(절대 rip) · EDI = k · RSP ≡ 8.  rw = vec.
         *   io_gp(c, port, 폭) → bail? → rip = next_rip → inout(c, port, 폭|플래그) → rip 이 그대로면 옛 rip 되돌림,
         *   아니면(장치가 rip 을 정했다 — APM 포트의 SMM 진입) **done = k+1 · RIPSET** 으로 블록을 떠난다.
         *   자리가 절대 다음 rip 을 실으므로 옛 rip 을 프레임에 두었다가
         *   되돌리고, 장치가 바꾼 경우는 이름 붙여 나간다 (`JIT_RET_KIND_RIPSET`).  rip 은 폭 rw 로 쓴다.
         *   겹을 건너는 것은 이 스텁의 스택 프레임에 (RSP-56: [0] 포트 [8] 플래그 [16] next_rip [24] 옛 rip [32] 쓴 뒤의
         *   rip 32 비트 — R12~R15 는 게스트 집이라 스크래치로 안 쓴다). */
        UINT8 rw = vec; UINT32 ok, same;
        je_sub_rsp(e, 56u);                                                 /* ≡ 0 */
        je_store_d(e, JR_RSI, 8, JR_RSP, 0);                                /* [rsp+0]  = 포트 */
        je_store_d(e, JR_R11, 8, JR_RSP, 8);                                /* [rsp+8]  = 폭|플래그 */
        je_store_d(e, JR_R10, 8, JR_RSP, 16);                               /* [rsp+16] = next_rip */
        if (homes) je_flush_homes(e);
        je_mov_rr_w(e, 4, JR_RBX, JR_RDI);                                  /* ebx = k */
        je_mov_rr64(e, JR_RDI, JR_BASE);
        je_mov_rr_w(e, 4, JR_RDX, JR_R11); je_alu_ri(e, JALU_AND, 4, JR_RDX, 0xFFu);   /* edx = 폭 · esi = 포트 (그대로) */
        if (xg) je_xmm_guard(e);                                            /* §xmm-res */
        je_movabs(e, JR_RAX, JIT_C_ADDR(jit_helper_io_gp));
        je_call_reg(e, JR_RAX);
        je_u8(e, 0x84); je_u8(e, 0xC0); ok = je_jcc_fwd(e, 0x4);           /* test al,al ; je ok (0 = 진행) */
        je_add_rsp(e, 56u + 8u);
        je_mov_rr_w(e, 4, JR_RSI, JR_RBX);                                  /* esi = k (RBX 는 집 — reload 앞에 읽는다) */
        je_exit_cyc_dyn(e);
        je_exit_to_c(e, FALSE);                                             /* reload-8 ; ret → 호출자 */
        je_patch_fwd(e, ok);
        je_load(e, JR_RAX, 4, JIT_RIP_DISP);                                /* 옛 rip → 프레임 (집은 죽어 있다) */
        je_store_d(e, JR_RAX, 8, JR_RSP, 24);
        je_load_d(e, JR_RCX, 8, JR_RSP, 16);                                /* rcx = next_rip */
        je_store(e, JR_RCX, rw, JIT_RIP_DISP);                              /* rip = next_rip (폭 rw) */
        je_load(e, JR_RAX, 4, JIT_RIP_DISP);                                /* 쓴 뒤의 rip(32) → 프레임 — 겹 뒤 대조용 */
        je_store_d(e, JR_RAX, 8, JR_RSP, 32);
        je_mov_rr64(e, JR_RDI, JR_BASE);
        je_load_d(e, JR_RSI, 8, JR_RSP, 0);                                 /* rsi = 포트 */
        je_load_d(e, JR_RDX, 8, JR_RSP, 8);                                 /* rdx = 폭|플래그 */
        if (xg) je_xmm_guard(e);                                            /* §xmm-res */
        je_movabs(e, JR_RAX, (UINT64)(UINTN)fn);                            /* jit_helper_inout */
        je_call_reg(e, JR_RAX);
        je_load(e, JR_RAX, 4, JIT_RIP_DISP);                                /* 장치가 rip 을 바꿨나 */
        je_load_d(e, JR_RCX, 8, JR_RSP, 32);
        je_alu_rr(e, JALU_CMP, 4, JR_RAX, JR_RCX);
        same = je_jcc_fwd(e, 0x4);                                          /* je same */
        je_add_rsp(e, 56u + 8u);                                            /* RIPSET — done = k+1, rip 은 장치의 것 */
        je_u8(e, 0x8D); je_u8(e, 0xB3); je_u32(e, JIT_RET(1u, JIT_RET_KIND_RIPSET));   /* lea esi, [rbx + 1 + RIPSET 종류] */
        je_exit_cyc_dyn(e);
        je_exit_to_c(e, FALSE);                                             /* reload-8 ; ret → 호출자 */
        je_patch_fwd(e, same);
        je_load_d(e, JR_RAX, 8, JR_RSP, 24);                                /* rip 되돌림 (32 비트 전체) */
        je_store(e, JR_RAX, 4, JIT_RIP_DISP);
        je_add_rsp(e, 56u);
        if (homes) je_load_homes(e);
        je_u8(e, 0xC3);
        return;
    }
    je_sub_rsp(e, 8u);
    if (homes) je_flush_homes(e);
    if (ret != JSTUB_RET_VALUE) je_mov_rr_w(e, 4, JR_RBX, JR_RDI);   /* ebx = k */
    je_mov_rr64(e, JR_RDI, JR_BASE);                             /* rdi = c */
    je_mov_rr64(e, JR_RDX, JR_R11);                              /* 인자 1 */
    je_mov_rr64(e, JR_RCX, JR_R10);                              /* 인자 2 (3·4 는 R8·R9 그대로) */
    if (xg) je_xmm_guard(e);                                            /* §xmm-res */
    je_movabs(e, JR_RAX, (UINT64)(UINTN)fn);
    je_call_reg(e, JR_RAX);
    if (ret == JSTUB_RET_VALUE) {
        je_mov_rr64(e, JR_RSI, JR_RAX);                          /* 결과 → RSI (집 되읽기 앞) */
    } else {
        UINT32 ok;
        if (ret == JSTUB_RET_GATE) { je_u8(e, 0x85); je_u8(e, 0xC0); ok = je_jcc_fwd(e, 0x4); }   /* test eax,eax ; je ok */
        else                       { je_u8(e, 0x84); je_u8(e, 0xC0); ok = je_jcc_fwd(e, 0x5); }   /* test al,al ; jnz ok */
        if (ret == JSTUB_RET_FAULT) je_raise_fault(e, vec, err);
        je_add_rsp(e, 8u + 8u);                                  /* pad · 반환 주소 */
        je_mov_rr_w(e, 4, JR_RSI, JR_RBX);                       /* esi = k */
        je_exit_cyc_dyn(e);
        je_exit_to_c(e, FALSE);                                  /* reload-8 ; ret → 호출자 */
        je_patch_fwd(e, ok);
    }
    je_add_rsp(e, 8u);
    if (homes) je_load_homes(e);
    je_u8(e, 0xC3);                                              /* ret → 자리 뒤 */
}
typedef struct { void *fn; int ret; UINT8 vec; INT32 err; const char *name; } jit_call_stub_desc_t;
/* §jit-abi — every helper of the list is called from emitted code: a redeclaration with JIT_ABI is a compile error on
 * Windows if the helper's own declaration lacks it (efi.h JIT_C_ADDR, the file-scope twin). */
#define JSTUB_ABI(n, sym, ret, vec, err) extern __typeof__(sym) sym JIT_ABI;
JIT_DSL_STUBS(JSTUB_ABI)
#undef JSTUB_ABI
#define JSTUB_D(n, sym, ret, vec, err) { (void *)&sym, JSTUB_RET_##ret, (UINT8)(vec), (INT32)(err), #n },
static const jit_call_stub_desc_t g_jit_call_stub_desc[JSTUB_N] = { JIT_DSL_STUBS(JSTUB_D) };
#undef JSTUB_D

/* ── ★§x87-slow-stub (④, 2026-09-18) — x87/SIMD 포인터 구멍(레시피 9)의 느린 팔도 공용 스텁으로 ──────────
 * 들어올 때 RSI = 그릇 · EDI = k · R11D = len · RSP ≡ 8 (브래킷 없음 — `jit_emit_x87_ptr` 의 규약).
 * 겹 `jit_x87_ptr_p(c, jea, len, wflags)` — wflags 는 축(8 값: store | env<<1 | align<<2), homes 도 축.
 * 나갈 때 **RSI = 호스트 포인터** (빠른 길과 같은 자리 — `done:` 의 `mov rax,rsi` 하나가 둘을 받는다).
 * 못 주면(0) 블록을 떠난다 — 그 명령은 `ih_x87` 위임이 받는다. */
static void jit_emit_x87_slow_stub_body(jit_emit_t *e, UINT8 wflags, BOOLEAN homes)
{
    UINT32 ok;
    je_sub_rsp(e, 8u);
    if (homes) je_flush_homes(e);
    je_mov_rr_w(e, 4, JR_RBX, JR_RDI);                           /* ebx = k (집은 죽어 있다) */
    je_mov_rr64(e, JR_RDI, JR_BASE);                             /* rdi = c · rsi = 그릇 */
    je_mov_rr_w(e, 4, JR_RDX, JR_R11);                           /* edx = len */
    je_mov_imm (e, JR_RCX, wflags);                              /* ecx = is_write | ctrl<<1 | align<<2 */
    je_movabs  (e, JR_RAX, JIT_C_ADDR(jit_x87_ptr_p));
    je_call_reg(e, JR_RAX);
    je_test_rr (e, 8, JR_RAX, JR_RAX);                           /* 0 = 못 준다 */
    ok = je_jcc_fwd(e, 0x5);
    je_add_rsp(e, 8u + 8u);                                      /* pad · 반환 주소 */
    je_mov_rr_w(e, 4, JR_RSI, JR_RBX);                           /* esi = k → 위임 */
    je_exit_cyc_dyn(e);
    je_exit_to_c(e, FALSE);                                      /* reload-8 ; ret → 호출자 */
    je_patch_fwd(e, ok);
    je_mov_rr64(e, JR_RSI, JR_RAX);                              /* 포인터 → RSI (reload-8 앞) */
    je_add_rsp(e, 8u);
    if (homes) je_load_homes(e);
    je_u8(e, 0xC3);
}

/* 자리 — 앞 느린 팔.  브래킷 하나 안(host_stack 16)에서만 (셸의 되감기 깊이가 그 전제다).
 * ★§proc ⑤ — 모든 잔류 접근이 DSL 겹으로 간다: 폭 1·2·4·6·8 · 세그먼트 ES~GS · 스택 주소(SS.D 런타임)·값에 달린 주소도
 *   (둘 다 lin 은 EA 머리가 이미 세웠다 — 잎은 `off = lin − base` 로 정본을 부른다).  자격 밖은 없다 — 있으면 죽는다. */
static unsigned jit_proc_wi(UINT8 w)
{ return (w == 1u) ? 0u : (w == 2u) ? 1u : (w == 4u) ? 2u : (w == 6u) ? 3u : 4u; }
static BOOLEAN jit_res_proc_ok(const jea_t *J, UINT8 memf)
{
    (void)memf;
    return (J->w == 1u || J->w == 2u || J->w == 4u || J->w == 6u || J->w == 8u) && J->seg < 6u;
}
/* ══ §mmio-first — 느린 착지의 첫 줄 = 장치 검사 (2026-09-27, 사용자 설계) ═══════════════════════════════════════
 *
 * 꼬리의 «태그 불일치» 출구 «하나만» 여기로 온다 (세그 게이트·#AC·자기 블록·줄 걸침 출구는 일반 착지로).  태그
 * 불일치로 왔으면 같은 항목을 `P | TLB_TAG_DEV` 로 다시 비교한다 — 맞으면 장치 프레임이고, 권한·A/D·페이지 걸침이
 * 그 값에 접혀 있으므로 일반 느린 길(mem_get · mem_put_front)의 재판정이 필요 없다.  안 맞으면 일반 착지로.
 * ★자격: 폭 1·2·4 (장치 proc 의 축) · 관측(§wroff/§rdoff)이 번역 시점에 무장돼 있지 않음 — 무장이면 꼬리가 무조건
 *   느린 길로 가고(그 출구도 태그 출구와 같은 착지다) 관측은 정본 깔때기에 산다.
 * 들어올 때: RSI = lin · RDI = &항목 (A·B 두 꼬리 모두 태그 비교 «앞» 에서 세운다) · 브래킷 열림.  R11 을 쓴다. */
static BOOLEAN jit_dev_first_ok(UINT8 w, BOOLEAN wr)
{
    if (w != 1u && w != 2u && w != 4u) return FALSE;
    return !(wr ? (g_jit_store_native_off || g_load_native_off) : g_load_native_off);
}
/* §dev-noflags — 위 판정의 «플래그 무관» 판 (2026-09-28, 사용자 지시).  `cmp` 대신 `not`/`lea`/`jrcxz` 와 BMI2 시프트만
 *   쓴다 — 그래서 판정에 브래킷(pushf/popf)이 필요 없다 (A 판은 페이지 시프트 둘만 괄호 안).  RCX 를 스크래치로 쓰므로 게스트 ECX 가 스택에 있는 B 판 착지
 *   («pop rcx» 앞)에서만 부른다.  들어올 때 RSI = lin · RDI = &항목.  «장치 아님» 출구 둘(태그 · 감시 세대)을 돌려준다 —
 *   호출자가 일반 착지 입구(pop rcx · 브래킷 앞)로 잇는다.  맞으면 떨어진다 (RCX·R11 은 죽었다).
 *   ★mem-stat 계수는 없다 — 직행(`jit_dev_direct_ok`)은 mem-stat 판을 빼므로 이 판정도 직행에서만 쓴다. */
/* 장치 proc 호출 — 셸이 값을 스크래치에 두고 RSI = &scratch · RDI = 0 으로 돌아온다 (일반 느린 팔과 같은 규약). */
/* ══ §dev-direct — 장치 «직행»: 자리 → call proc → call 영역 콜백 (2026-09-27, 사용자 설계) ══════════════════════
 *
 * 착지가 태그(§mmio-first)와 감시 세대(§pte-watch)로 항목을 확정했으므로 이 길에는 판정·실패가 없다 — 셸(k·상태 분기·
 * 되감기)도, 잎(C)도 없이 DSL proc(`mem_devget`/`mem_devput`, `direct`)을 곧장 부르고, 그 안에서 영역의 모드별 콜백을
 * 한 번 부른다.  ★자격: 계측이 영역 입구에 사는 판은 제외 — 기록/재생(JRR: 읽기값을 `region_read` 가 적고 덮는다) ·
 *   dev-stat(영역 입구 계수) · mem-stat(잎 입구 분류).  그 판은 셸·잎 길(`mem_dev`·`mem_put_back`)을 그대로 탄다.
 *   셋 다 기동에 정해진다(재생은 도중에 «꺼질» 수 있을 뿐 — 그 뒤 번역은 직행을 낸다, 앞 번역은 옛 길 그대로 옳다). */
static BOOLEAN jit_dev_direct_ok(void)
{
    return !g_mem_stat && !g_dev_stat && g_jrr_mode == JRR_OFF
        && (!g_hyb_meter || hyb_thunk_countable());   /* §hyb-meter — 계측 판은 썽크가 스스로 센다 (못 짚으면 영역 입구로) */
}
/* 직행 읽기 — proc 이 값을 RSI 에 돌려준다.  셸과 같은 규약으로 마무리: [scratch] = 값 · RSI = &scratch · RDI = 0. */

static UINT8 *g_rd_stub[28];                     /* §rd-stub — 정의·굽기는 `jit_emit_rd_stub` 곁 */
static UINT8 *g_wf_stub[34], *g_wb_stub[40];     /* §w-stub — 정의·굽기는 `jit_emit_wf_stub` 곁 */
#define WF_NF(wi, cpl3)          ((wi) * 2u + (cpl3))                           /* 0..5  장치 순수 저장 (플래그 괄호 없음) */
#define WF_GEN(ix)               (6u + (ix))                                     /* 6..9  일반 */
#define WF_DEV(wi, cpl3, ix)     (10u + (((wi) * 2u + (cpl3)) * 4u) + (ix))      /* 10..33 장치 RMW */
#define WB_IX(wi, ix, direct)    ((((wi) * 4u) + (ix)) * 2u + (direct))          /* 0..39 */
/* 부팅에 한 번 — x87 포인터 스텁 JIT_SLOWSTUB_N(16) 벌과 겹 스텁 JIT_CALLSTUB_N 벌을 RWX 페이지에 굽고 표를 세운다.
 *   §strict: 하나라도 못 구우면 죽는다. */
static UINT32 g_jit_stub_pos;                                  /* §proc — 스텁 페이지의 다음 빈 자리 (proc 이 이어 굽는다) */
static void jit_build_res_slow_stubs(void)
{
    UINT32 pos = 0, cap = JIT_STUB_PAGES * 4096u;
    _Static_assert(JIT_STUB_PAGES * 4096u == JIT_STUB_AREA, "§stub-near — JIT_STUB_AREA 가 JIT_STUB_PAGES 와 어긋난다");
    if (jit_arena_reserve()) {                                    /* §stub-near — 예약 안 proc 영역 뒤 (블록과 ±2 GB) */
        UINT8 *at = g_jit_arena_va + g_jit_arena_cap + (2u << 20) + g_jit_ring_bytes + JIT_PROC_AREA;
        void *r = mmap(at, JIT_STUB_AREA, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        g_jit_stub_page = (r == (void *)at) ? at : (UINT8 *)0;
        serial_printf("[jit] 코드 지도: 고정 proc 페이지 %p (+%x)\n", at, (UINT64)JIT_STUB_AREA);
    }
    if (!g_jit_stub_page) jit_strict_die("스텁 페이지", "RWX 페이지를 못 얻었다");
    g_xmm_guard_on = (cpuid_features() & CPUF_SSE) != 0u;      /* §guard-sse — 스텁·썽크를 굽기 «전» (부품은 판 안에서 안 바뀐다) */
    serial_printf("[jit] §guard-sse: XMM 가드 %a (부품 SSE %a)\n", g_xmm_guard_on ? "구움" : "안 구움", g_xmm_guard_on ? "있음" : "없음");
    for (unsigned n = 0; n < JIT_SLOWSTUB_N; n++) {
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        {   unsigned i = n - JIT_SLOWSTUB_X87;                   /* wflags(8) × homes(2) */
            jit_emit_x87_slow_stub_body(&e, (UINT8)(i / 2u), (BOOLEAN)(i % 2u));
        }
        if (e.overflow) jit_strict_die("x87 포인터 스텁", "페이지가 찼다");
        g_jit_slow_stub[n]     = g_jit_stub_page + pos;
        g_jit_slow_stub_len[n] = e.len;
        pos = (pos + e.len + 15u) & ~15u;                         /* 다음 스텁은 16 정렬 */
    }
    /* §call-stub — 겹 스텁: 목록 × homes.  같은 페이지 뒤에 이어서. */
    for (unsigned n = 0; n < JIT_CALLSTUB_N; n++) {
        const jit_call_stub_desc_t *d = &g_jit_call_stub_desc[n / 2u];
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        jit_emit_call_stub_body(&e, d->fn, d->ret, d->vec, d->err, (BOOLEAN)(n & 1u));
        if (e.overflow) jit_strict_die("겹 스텁", "페이지가 찼다");
        g_jit_call_stub[n]     = g_jit_stub_page + pos;
        g_jit_call_stub_len[n] = e.len;
        pos = (pos + e.len + 15u) & ~15u;
    }
    {   jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };   /* §xmm-res — 내리기 스텁 */
        jit_emit_xmm_spill_stub(&e);
        if (e.overflow) jit_strict_die("§xmm-res", "스텁 페이지가 찼다");
        g_jit_xmm_spill_stub = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u; }
    {   jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };   /* §sse-mem — 싣기 스텁 */
        jit_emit_xmm_spill_stub_fn(&e, (void *)jit_simd_xmm_enter);
        if (e.overflow) jit_strict_die("§sse-mem", "스텁 페이지가 찼다");
        g_jit_xmm_load_stub = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u; }
    g_jit_stub_pos = pos;                                        /* §proc 이 여기부터 잇는다 */
    {   const char *pmv = getenv("JIT_PERFMAP");   /* §perfmap — 스텁 페이지의 x87 스텁 · 겹 스텁 */
        if (pmv && *pmv == '1') { char fn_[64]; snprintf(fn_, sizeof fn_, "/tmp/perf-%d.map", (int)getpid());
            FILE *pm = fopen(fn_, "a");
            if (pm) {
                for (unsigned n = 0; n < JIT_SLOWSTUB_N; n++) if (g_jit_slow_stub[n])
                    fprintf(pm, "%lx %x slowstub_%u\n", (unsigned long)(UINTN)g_jit_slow_stub[n], (unsigned)g_jit_slow_stub_len[n], n);
                for (unsigned n = 0; n < JIT_CALLSTUB_N; n++)
                    fprintf(pm, "%lx %x callstub_%s_h%u\n", (unsigned long)(UINTN)g_jit_call_stub[n], (unsigned)g_jit_call_stub_len[n],
                            g_jit_call_stub_desc[n / 2u].name ? g_jit_call_stub_desc[n / 2u].name : "?", n & 1u);
                fclose(pm); } } }
    /* 자리 길이 — §insn-bound 의 «느린 팔» 항.  손으로 안 적는다: proc 자리는 `mov edi,k ; movabs r11 ; call [rbp+d]` 고정 22 B
     *   + 세그 착지(`jmp over` 5 + `add esi,[rbp+base]` 6) · 뒤 구멍은 브래킷 10 + 스크래치 되읽기 ≤ 13 + 자리 22 (재서 적는다). */
    g_jit_res_site_len      = 5u + 10u + 7u + 5u + 6u;
    g_jit_res_back_site_len = 10u + 13u + 5u + 10u + 7u;
    JLOGF("[jit] 스텁 페이지: x87 %d 벌 · 겹 스텁 %d 벌 (%s homes=1 %d B · VALUE %d B) · %d B (§proc 이 이어 굽는다)\n",
          (UINT64)(JIT_SLOWSTUB_N - JIT_SLOWSTUB_X87), (UINT64)JIT_CALLSTUB_N, (UINT64)(UINTN)g_jit_call_stub_desc[0].name,
          (UINT64)g_jit_call_stub_len[JSTUB_IDX(0, 1)], (UINT64)g_jit_call_stub_len[JSTUB_IDX(JSTUB_JIT_HELPER_WRCR_VALUE, 1)],
          (UINT64)pos);
}
/* `jit_run` 마다 — 자리의 `call [rbp+d]` 가 짚는 표.  `jit_ensure()` 뒤라 스텁은 있다. */
void jit_vcpu_bind_stubs(jit_vcpu_t *vc)
{
    for (unsigned n = 0; n < JIT_SLOWSTUB_N; n++) vc->slow_stub[n] = g_jit_slow_stub[n];
    for (unsigned n = 0; n < JIT_CALLSTUB_N; n++) vc->call_stub[n] = g_jit_call_stub[n];   /* §call-stub */
    for (unsigned n = 0; n < 28u; n++) vc->rd_stub[n] = g_rd_stub[n];                       /* §rd-stub */
    for (unsigned n = 0; n < 34u; n++) vc->wf_stub[n] = g_wf_stub[n];                       /* §w-stub */
    for (unsigned n = 0; n < 40u; n++) vc->wb_stub[n] = g_wb_stub[n];
    for (unsigned i_ = 0; i_ < 4u; i_++)                                                    /* §proc · §novar 검증판 */
        vc->proc_shell[i_] = g_jit_shell_poison ? g_jit_proc_shell_poison[i_] : g_jit_proc_shell[i_];
    for (unsigned i_ = 0; i_ < JIT_OPPROC_N; i_++) vc->op_proc[i_] = g_jit_op_proc[i_];      /* §op-proc */
    vc->op_shell = g_jit_op_shell;
    for (unsigned s_ = 0; s_ < 12u; s_++) vc->seg_proc[s_] = g_jit_seg_proc[s_];           /* §desc-nocache — PM 판 · V86 판 */
    for (unsigned c_ = 0; c_ < 8u; c_++) vc->ibridge[c_] = g_ibridge_stub[c_];             /* §ibridge */
    vc->xmm_load  = g_jit_xmm_load_stub;                                                    /* §sse-mem */
    vc->xmm_spill = g_jit_xmm_spill_stub;                                                   /* §xmm-res */
}
/* 계측 — 내린 자리 (반환 주소) 의 이름.  작은 값은 C 의 표지 (1 퇴장의 되쓰기 · 2 게이트의 폴트 · 0 블록 복귀). */
const char *jit_xmm_site_name(UINT64 site, char *buf, UINT32 cap)
{
    if (site < 16u) { snprintf(buf, cap, "%s", site == 0 ? "블록복귀" : site == 1 ? "퇴장되쓰기" : site == 2 ? "게이트폴트" : site == 3 ? "r0#PF" : site == 4 ? "XMM_RES=0" : site == 5 ? "드라이버복귀" : "?"); return buf; }
    for (unsigned n = 0; n < JIT_CALLSTUB_N; n++)
        if (g_jit_call_stub[n] && site >= (UINT64)(UINTN)g_jit_call_stub[n] && site < (UINT64)(UINTN)g_jit_call_stub[n] + g_jit_call_stub_len[n]) {
            snprintf(buf, cap, "%s", g_jit_call_stub_desc[n / 2u].name ? g_jit_call_stub_desc[n / 2u].name : "call?"); return buf; }
    for (unsigned n = 0; n < JIT_SLOWSTUB_N; n++)
        if (g_jit_slow_stub[n] && site >= (UINT64)(UINTN)g_jit_slow_stub[n] && site < (UINT64)(UINTN)g_jit_slow_stub[n] + g_jit_slow_stub_len[n]) {
            snprintf(buf, cap, "x87slow#%u", n); return buf; }
    {   /* 가장 가까운 «앞» 시작점 — 표 이름 + 거리 (몸 길이를 모르는 표) */
        const char *best_n = 0; unsigned best_i = 0; UINT64 best_d = ~0ull;
#define MTR_NEAR(arr, cnt, nm) for (unsigned i_ = 0; i_ < (cnt); i_++) if ((arr)[i_] && site >= (UINT64)(UINTN)(arr)[i_] && site - (UINT64)(UINTN)(arr)[i_] < best_d) { best_d = site - (UINT64)(UINTN)(arr)[i_]; best_n = nm; best_i = i_; }
        MTR_NEAR(g_rd_stub, 28u, "rd") MTR_NEAR(g_wf_stub, 34u, "wf") MTR_NEAR(g_wb_stub, 40u, "wb")
        MTR_NEAR(g_jit_proc_shell, 4u, "shell") MTR_NEAR(g_jit_op_proc, JIT_OPPROC_N, "opproc") MTR_NEAR(g_jit_seg_proc, 12u, "seg") MTR_NEAR(g_ibridge_stub, 8u, "ibridge")
#undef MTR_NEAR
        if (best_n && best_d < 4096u) { snprintf(buf, cap, "%s#%u+%lu", best_n, best_i, (unsigned long)best_d); return buf; }
    }
    if (g_jit_stub_page && site >= (UINT64)(UINTN)g_jit_stub_page && site < (UINT64)(UINTN)g_jit_stub_page + JIT_STUB_PAGES * 4096u) {
        snprintf(buf, cap, "stubpage+%lx", (unsigned long)(site - (UINT64)(UINTN)g_jit_stub_page)); return buf; }
    snprintf(buf, cap, "%lx", (unsigned long)site);
    return buf;
}
/* ── §mem-b 앞 구멍 — 판 고르기 · 머리 · 닫힌 읽기 · 열린 쓰기 ─────────────────────────────── */
/* B 꼴 앞 구멍을 설 수 있나 — 블록·접근 조건 (두 판 공통 · A 판은 BMI2 자리만 바꿔 낸다). */
static BOOLEAN jit_mem_b_form_ok(const jit_emit_t *e, const jea_t *J, BOOLEAN wr)
{
    if (g_mem_stat || JIT_HAS_AC(g_xlate_mode)) return FALSE;
    if (wr ? (g_jit_store_native_off || g_load_native_off) : g_load_native_off) return FALSE;
    if (J->w != 1u && J->w != 2u && J->w != 4u && J->w != 6u && J->w != 8u && J->w != 10u && J->w != 16u) return FALSE;   /* 16 = SSE m128 (§xmm-r2 — x87 포인터 길만 준다) · 10 = x87 m80 (앞 구멍 둘은 호출처가 10 을 안 준다) */
    (void)e;
    return TRUE;
}
static BOOLEAN jit_mem_b_use(const jit_emit_t *e, const jea_t *J, BOOLEAN wr)
{
    return jit_mem_b_form_ok(e, J, wr);
}
/* ══ jem 레시피 잎 (emit/res.jem → build/jem_res.inc) — 블록 번역 · proc 굽기가 같이 부른다 ══ */
/* 블록 상수 축 — §pacer `pc` (0 끔 · 1 청구 · 2 청구 + 검사) */
#define JEM_PC  ((g_pace_on >= 2u) ? 2u : g_pace_on ? 1u : 0u)
#include "jem_res.inc"
/* 플래그 내리기 · 올리기 (jit_emit.h 의 손 판과 같은 바이트) */
_Static_assert(JIT_RFLAGS_DISP == (INT8)offsetof(jit_cpu_t, rflags), "res.jem RFL 칸");
static void je_flags_merge_jem(jit_emit_t *e)
{
    const UINT32 at = e->len;
    (void)jem_flags_merge_tab(e);                                   /* pushfq ; pop rsi ; mov rdi,[rfl] ; and ; and ; or ; mov [rfl],rdi */
}
static void je_flags_load_jem(jit_emit_t *e)
{
    const UINT32 at = e->len;
    (void)jem_flags_load_tab(e);                                    /* mov rsi,rax ; bt [rfl],11 ; mov al,7F ; adc al,0 ; mov ah,[rfl] ; sahf ; mov rax,rsi */
}
/* 블록 번역 판 — jem.  바이트는 손 판과 같다. */
static void jb_flags_merge(jit_emit_t *e) { je_flags_merge_jem(e); }
static void jb_flags_load(jit_emit_t *e) { je_flags_load_jem(e); }   /* 헬퍼가 센다 */
static void jb_flush_flags(jit_emit_t *e, UINT8 *flags_live)
{
    if (*flags_live) { jb_flags_merge(e); *flags_live = 0; }
}
/* `je_bail_if_selfmod_live` 의 블록 판 — 표지 `g_selfmod_hit` · 플래그 내리기만 jem. */
static void jb_bail_if_selfmod_live(jit_emit_t *e, UINT32 committed)
{
    je_u8(e, 0x51);                                   /* push rcx               */
    je_movabs(e, JR_RCX, (UINT64)(UINTN)&g_selfmod_hit);   /* rcx = &g_selfmod_hit   */
    je_u8(e, 0x0F); je_u8(e, 0xB6); je_u8(e, 0x09);   /* movzx ecx, byte [rcx]  */
    je_u8(e, 0xE3);                                   /* jrcxz miss (patched)   */
    UINT32 dpos = e->len; je_u8(e, 0);
    je_u8(e, 0x59);                                   /* pop rcx                */
    jb_flags_merge(e);                                /* 명령 경계 — 호스트 플래그가 게스트 플래그다 */
    je_exit_value(e, committed);                      /* mov esi, committed     */
    je_exit_to_c(e, (BOOLEAN)e->homes_live);
    if (!e->overflow) {
        if (e->len - (dpos + 1) > 127u) e->overflow = 1;
        else e->buf[dpos] = (UINT8)(e->len - (dpos + 1));
    }
    je_u8(e, 0x59);                                   /* miss: pop rcx          */
}
/* §ac-axis 게이트 — 계약은 위 선언 자리. */
static void jit_emit_ac_gate(jit_emit_t *e, UINT8 w, UINT32 *sites, int *nsites)
{
    if (!JIT_HAS_AC(g_xlate_mode) || w < 2u) return;
    (void)jem_ac_gate_tab(e, (UINT32)(w - 1u), sites, nsites);   /* JNZ → slow (#AC 는 느린 길이 낸다) */
}
/* 장치 판정 (§mmio-first) — 계약은 위 선언 자리.  «장치 아님» jmp 의 자리를 돌려준다 (호출자가 일반 착지로 잇는다). */
static UINT32 jit_emit_dev_tag_check(jit_emit_t *e, UINT8 w, BOOLEAN wr)
{
    const unsigned cpl3 = (g_xlate_mode & JIT_MODE_CPL3) != 0u;
    UINT32 gen = 0u;
    (void)jem_dev_tag_tab[wr ? 1u : 0u][cpl3][(w <= 1u) ? 1u : 0u][g_mem_stat ? 1u : 0u]
        (e, (UINT8)(w - 1u), (UINT64)(UINTN)&g_ms_devfirst[wr ? 1 : 0], &gen);
    return gen;
}
/* §dev-noflags — 위 판정의 «플래그 무관» 판.  계약은 위 선언 자리. */
static void jit_emit_dev_tag_check_nf(jit_emit_t *e, UINT8 w, BOOLEAN wr, UINT32 *miss_tag, UINT32 *miss_gen)
{
    const unsigned cpl3 = (g_xlate_mode & JIT_MODE_CPL3) != 0u;
    (void)jem_dev_tag_nf_tab[wr ? 1u : 0u][cpl3][(w <= 1u) ? 1u : 0u][g_mem_b ? 0u : 1u](e, (UINT8)(w - 1u), miss_tag, miss_gen);
}
/* 장치 proc 호출 — 셸이 값을 스크래치에 두고 RSI = &scratch · RDI = 0 으로 돌아온다 (일반 느린 팔과 같은 규약). */
static void jit_emit_dev_proc_call(jit_emit_t *e, const jea_t *J, UINT32 k, BOOLEAN wr, BOOLEAN flags_live, UINT8 memf)
{
    const unsigned pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u;
    UINT8 *pr = jit_proc_addr_mem_dev(jit_proc_wi(J->w), J->seg, wr ? 1u : 0u, pe);
    (void)jem_proc_call_tab(e, k, (UINT64)(UINTN)pr, (UINT32)JIT_PROCSHELL_DISP(JIT_SHELL_IX(flags_live, memf)));
}
/* 직행 읽기 — proc 이 값을 RSI 에 돌려준다.  셸과 같은 규약으로 마무리: [scratch] = 값 · RSI = &scratch · RDI = 0. */
static void jit_emit_dev_direct_get(jit_emit_t *e, const jea_t *J, BOOLEAN wr, UINT8 memf)
{
    (void)jem_dev_direct_get_tab(e, (UINT64)(UINTN)jit_dev_thunk_get(jit_proc_wi(J->w), wr ? 1u : 0u, (memf & JIT_MEMF_NOVAR) ? 1u : 0u));
}
/* A 머리 — 집에서 lea · 스택은 SS.D 로 접기 · 덧셈 · FLAT 이면 끝 · 세그 변환.  계약은 위 선언 자리. */
static int jit_emit_res_ea_head(jit_emit_t *e, const jea_t *j, BOOLEAN is_write,
                                UINT32 *sites, int *nsites)
{
    const UINT8 hb = (j->base  != 0xFFu && j->base  < 8u) ? g_jit_reg_home[j->base]  : JR_NONE;
    const UINT8 hi = (j->index != 0xFFu && j->index < 8u) ? g_jit_reg_home[j->index] : JR_NONE;
    if ((j->base != 0xFFu && hb == JR_NONE) || (j->index != 0xFFu && hi == JR_NONE)) return -1;
    if (j->shift > 3u) return -1;
    const unsigned hbv = (hb != JR_NONE), hiv = (hi != JR_NONE);
    const unsigned ak = (j->a32 == JEA_A32_STACK) ? 2u : j->a32 ? 1u : 0u;
    const unsigned rex = (hbv && hb >= 8u) || (hiv && hi >= 8u);
    (void)jem_ea_base_b_tab[0][hbv][hiv][(j->disp >= -128 && j->disp <= 127) ? 1u : 0u][rex][ak][0](e, j->base, j->index, j->shift, j->disp);
    if (ak == 2u && !JIT_IS_FLATBIT(g_xlate_mode)) (void)jem_ss_db_fold_tab(e);   /* §flat-axis — FLAT 이면 SS.D = 1 */
    if (j->add) (void)jem_ea_add_tab[j->add - JR_R8][j->a32 ? 1u : 0u](e);
    /* ★§flat-axis — FLAT 블록의 ES/SS/DS: base 0·limit 4G·데이터 RW 가 번역 시간 상수라 게이트도 `+ base` 도
     *   없다.  RSI 는 이미 선형 주소다 (a16 마스킹은 위에서 끝났다).  스택 경로(SS)도 여기서 빠진다. */
    if (JIT_IS_FLAT(g_xlate_mode) && (j->seg == VM_SEG_ES || j->seg == VM_SEG_SS || j->seg == VM_SEG_DS)) {
        g_flat_skips++;
        return 0;
    }
    return jit_emit_ea_segtrans_live(e, j, is_write, g_xlate_mode, sites, nsites);
}
/* 파일 판 EA 머리 — 칸에서 ① 산술 → 값에 달린 주소의 덧셈 → ②③ 세그 변환.
 * ★★폭은 이 머리에게 «한계 검사의 상수» 하나다 (`off + (w-1) <= limit`) — 8·10(x87 m64/m80)도 구조적으로 통과한다.
 * ★덧셈은 오프셋 산술 «뒤», 세그먼트 번역 «앞» — 한계 검사가 «합» 을 봐야 한다.  16 비트 주소 크기면 64 K 로 다시 감싼다. */
static int jit_emit_fast_ea_head_live(jit_emit_t *e, const jea_t *j, BOOLEAN is_write, UINT8 xmode,
                                      UINT32 *sites, int *nsites)
{
    const UINT8 w = j->w;
    if (w != 1 && w != 2 && w != 4 && w != 8 && w != 10 && w != 16) return -1;   /* 16 = SSE m128 (§xmm-r2 — 게이트는 w−1 을 즉치로 받는다) */
    if (jit_emit_ea_offset(e, j) != 0) return -1;
    if (j->add) {
        if (j->add < JR_R8 || j->add > JR_R11) jit_strict_die("파일 판 EA 머리", "덧셈 레지스터가 R8..R11 밖");
        (void)jem_ea_add_file_tab[j->add - JR_R8][j->a32 ? 1u : 0u](e);
    }
    return jit_emit_ea_segtrans_live(e, j, is_write, xmode, sites, nsites);
}
/* ① EA 산술 — RSI ← (base + index*scale + disp) & addrmask.  세그먼트도 한계 검사도 여기 없다.
 *   축: base 유무·폭 · index 유무·폭·미는가 · disp 유무 · addr32.  `shift` 는 0..3 으로 들어온다. */
static int jit_emit_ea_offset(jit_emit_t *e, const jea_t *j)
{
    const unsigned hb = (j->base != 0xFFu), hx = (j->index != 0xFFu);
    (void)jem_ea_off_tab[hb][hb && j->base_w == 2][hx][hx && j->index_w == 2][hx && j->shift != 0u][(UINT32)j->disp != 0u][j->a32 ? 1u : 0u]
        (e, j->base, j->index, j->shift, (UINT32)j->disp);
    return 0;
}
/* ②③ 세그먼트 변환 — 한계 게이트 + `+ seg.base`.  들어올 때 RSI = 오프셋, 나갈 때 선형 주소.
 * ★게이트는 폴트를 «구현하지» 않는다 — 조건이 안 맞으면 slow 로 보내고, 거기 lmem_get/put 이 완전한 검사와 폴트 전달을 한다.
 *   보호 모드(PE — V86 포함: 한계 0xFFFF 고정): seg_limit_vec 을 한 줄씩 옮긴 것 — expand-up 데이터 (ar & 0x9C/0x9E) 와
 *   expand-down 데이터 (`seg_access_vec`: 폴트 ⇔ off ≤ limit ∨ off > upper ∨ (upper − off) < w−1) 만 인라인.
 *   리얼(§seg-real): 캐시된 한계와 방향만 — expand-down 은 느린 길.  자리올림 검사는 addr32 에서만 (addr16 은 못 넘친다). */
static int jit_emit_ea_segtrans_live(jit_emit_t *e, const jea_t *j, BOOLEAN is_write, UINT8 xmode,
                                     UINT32 *sites, int *nsites)
{
    if (JIT_IS_FLAT(xmode) && (j->seg == VM_SEG_ES || j->seg == VM_SEG_SS || j->seg == VM_SEG_DS))
        return 0;   /* §flat-axis — 게이트도 `+ base` 도 없다 (모양 열거는 이 비트를 안 싣는다) */
    const unsigned w1 = (j->w <= 1u), a32 = j->a32 ? 1u : 0u;
    if (nsites && (xmode & 2u))
        (void)jem_st_pe_tab[j->seg][is_write ? 1u : 0u][w1][a32](e, (UINT8)(j->w - 1u), sites, nsites);
    else if (nsites)
        (void)jem_st_real_tab[j->seg][w1][a32](e, (UINT8)(j->w - 1u), sites, nsites);
    (void)jem_st_base_tab[j->seg](e);
    return 0;
}
/* B 머리.  `push rcx` 뒤에 부른다.  나갈 때 RSI = lin (0 확장).  세그 게이트의 느린 자리는 `xs` 로 — 거기서도 RSI = lin.
 * ★게이트는 미리 센 구간(`segfb`, §seg-bounds)을 읽는다: 통과 ⇔ lo ≤ off ∧ off+(w−1) ≤ hi (64 비트).  두 차이의
 *   부호(상위 32 비트)를 더한 값이 지표다.  A 의 live 게이트와 달리 읽기 가능한 코드 세그먼트도 빠른 길이다
 *   (정본 `seg_access_vec` 이 통과시키는 것은 전부). */
/* B 머리 — 조각은 jem: EA 몫 (ea_base_b) → 덧셈 (ea_add) → [게이트 스텁이 하면 끝] →
 *   [FLAT 데이터 세그면 끝] → 게이트 (합치기 판이면 RSI 상위로 · 아니면 분기 판 + 느린 출구). */
static int jit_emit_res_ea_head_b(jit_emit_t *e, const jea_t *j, BOOLEAN is_write, UINT32 *xs, int *nxs, BOOLEAN from_file)
{
    const UINT8 hb = (j->base  != 0xFFu && j->base  < 8u) ? g_jit_reg_home[j->base]  : JR_NONE;
    const UINT8 hi = (j->index != 0xFFu && j->index < 8u) ? g_jit_reg_home[j->index] : JR_NONE;
    if ((j->base != 0xFFu && hb == JR_NONE) || (j->index != 0xFFu && hi == JR_NONE)) return -1;
    if (j->shift > 3u || j->seg >= 6u) return -1;
    const unsigned hbv = (hb != JR_NONE), hiv = (hi != JR_NONE);
    const unsigned ak = (j->a32 == JEA_A32_STACK) ? 2u : j->a32 ? 1u : 0u;
    const unsigned sf = (ak != 2u || JIT_IS_SS32B0(g_xlate_mode) || g_stub_nogate) ? 0u : g_mem_b ? 1u : 2u;
    const unsigned rex = !from_file && ((hbv && hb >= 8u) || (hiv && hi >= 8u));
    (void)jem_ea_base_b_tab[from_file ? 1u : 0u][hbv][hiv][(j->disp >= -128 && j->disp <= 127) ? 1u : 0u][rex][ak][sf](e, j->base, j->index, j->shift, j->disp);
    if (j->add) (void)jem_ea_add_tab[j->add - JR_R8][j->a32 ? 1u : 0u](e);
    if (g_stub_nogate) return 0;
    const BOOLEAN dseg_ = (j->seg == VM_SEG_ES || j->seg == VM_SEG_SS || j->seg == VM_SEG_DS);
    if (JIT_IS_FLAT(g_xlate_mode) && dseg_) { g_flat_skips++; return 0; }
    const unsigned shape = (JIT_IS_ZD(g_xlate_mode) && dseg_) ? 2u : (JIT_IS_Z0(g_xlate_mode) && dseg_) ? 1u : 0u;
    if (g_z0_merge || !g_mem_b) {
        (void)jem_seg_gate_merge_tab[j->seg][is_write ? 1u : 0u][shape](e, (UINT8)(j->w - 1u));
        g_z0_stashed = TRUE;
        return 0;
    }
    (void)jem_seg_gate_b_tab[j->seg][is_write ? 1u : 0u][shape](e, (UINT8)(j->w - 1u));
    (void)jem_slow_if_rcx_tab(e, xs, nxs);
    return 0;
}
/* B 꼬리.  들어올 때: RSI = lin · RCX 대피됨(스택) · RDI/R11/RCX 자유.
 *   빠른 길 끝: RSI = 호스트 포인터 · `pop rcx` · (닫힘) `jmp done`.
 *   느린 분기: RSI = lin · RCX 는 아직 스택 — 착지가 `pop rcx` 한다.  자리는 `ex` 로 (닫힘은 꼬리 끝에 잇는다).
 */
/* 세그 게이트를 RSI 상위로 합친다 — 들어올 때 RSI = 오프셋 · 나갈 때 RSI = lin | (실패면 상위 ≠ 0).  모양: 0 일반 (하한 · 상한 · base) ·
 *   1 Z0 (상한 하나 · base 0) · 2 ZD (하한 하나 · base 0).  두 차이(64 비트 `lea`)의 상위를 `ja_hi_part` 로 «제자리에서» 뗀다 —
 *   플래그·BMI2 무관이라 두 판이 같은 바이트다.  RCX · RDI · R11 을 깬다. */
static void jit_emit_seg_gate_merge(jit_emit_t *e, UINT8 seg, UINT8 w, BOOLEAN is_write, unsigned shape)
{
    const UINT8 T = JR_RESTMP, C = JR_RCX;
    const int fb = (int)offsetof(jit_cpu_t, segfb) + (int)seg * JIT_SEGFB_SZ + (is_write ? 16 : 0);
    if (shape != 1u) {
        je_load_d(e, C, 8u, JR_BASE, fb);                        /* lo */
        je_not64(e, C);
        je_lea_bi(e, 8u, C, JR_RSI, C, 1);                       /* off − lo */
        ja_hi_part(e, C, C, JR_RDI);
        if (shape == 2u) { je_lea_bi(e, 8u, JR_RSI, JR_RSI, C, 0); return; }
    }
    je_load_d(e, T, 8u, JR_BASE, fb + 8);                        /* hi */
    je_lea_d64(e, JR_RDI, JR_RSI, (int)w - 1);
    je_not64(e, JR_RDI);
    je_lea_bi(e, 8u, T, T, JR_RDI, 1);                           /* hi − (off + w−1) */
    ja_hi_part(e, (shape == 1u) ? C : T, T, JR_RDI);
    if (shape == 0u) {
        je_lea_bi(e, 8u, C, C, T, 0);
        je_load_d(e, T, 4u, JR_BASE, (int)offsetof(jit_cpu_t, seg) + (int)seg * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base));
        je_lea_bi(e, 4u, JR_RSI, JR_RSI, T, 0);                  /* lin = off + base (32 비트 감김) */
    }
    je_lea_bi(e, 8u, JR_RSI, JR_RSI, C, 0);
}
/* RSI 를 SP 폭(SS.D)으로 접는다 — RCX 를 깬다 · 플래그 무관.  B 판 = `ss_ash` 만큼 shlx/shrx · A 판 = 두 폭을 칸에 두고
 *   `ss_ash`(0/16) 바이트 색인으로 고른다 (RDI 도 깬다). */
static void jit_emit_ss_fold_rsi(jit_emit_t *e)
{
    je_load_d(e, JR_RCX, 4u, JR_BASE, (int)offsetof(jit_cpu_t, ss_ash));
    if (g_mem_b) { je_shlx(e, 4u, JR_RSI, JR_RSI, JR_RCX); je_shrx(e, 4u, JR_RSI, JR_RSI, JR_RCX); return; }
    const int sp_ = (int)offsetof(jit_cpu_t, sp_sel);
    je_store_d(e, JR_RSI, 8u, JR_BASE, sp_);                                   /* [0] = 32 비트 */
    je_movx_rr(e, JR_RDI, JR_RSI, 2u, 4u, FALSE); je_store_d(e, JR_RDI, 8u, JR_BASE, sp_ + 16);   /* [2] = 16 비트 */
    je_rex_x(e, 8u, JR_RSI, JR_RCX, JR_BASE); je_u8(e, 0x8B); je_mem(e, JR_RSI, JR_BASE, JR_RCX, 0u, sp_, 0);   /* mov rsi,[rbp+rcx+칸] */
}
static int jit_mem_b_tail_idx(UINT8 w)
{
    int wi = (w == 1u) ? 0 : (w == 2u) ? 1 : (w == 4u) ? 2 : (w == 6u) ? 3 : (w == 8u) ? 4 : (w == 10u) ? 5 : (w == 16u) ? 6 : -1;
    return (wi < 0) ? -1 : wi * 2 + (((g_xlate_mode & JIT_MODE_CPL3) != 0u) ? 1 : 0);
}
/* 대기 중인 착지를 낸다 (`jmp 너머 ; 착지…`).  FALSE = rel8 이 안 닿는다 (호출자가 명령을 되감는다). */
static BOOLEAN g_land_no_over;                                    /* §opproc ④ — ret 뒤에 내는 착지: `jmp 너머` 가 필요 없다 */
/* 착지의 끝 — DONE 으로.  DONE 이 착지 «바로 앞» (착지를 그 접근의 DONE 자리에서 낸 판 — `jit_land_now`) 이면 DONE ≡ 착지 너머라
 *   마지막 착지는 그대로 떨어지고, 그 앞 갈래는 너머로 뛴다. */
static void jit_land_back(jit_emit_t *e, const jit_land_t *is, UINT32 at0, BOOLEAN last, UINT32 *tox, unsigned *ntox)
{
    if (is->done == at0) { if (!last) tox[(*ntox)++] = je_jmp_fwd(e); return; }
    je_u8(e, 0xE9); je_u32(e, (UINT32)((INT32)is->done - (INT32)(e->len + 4u)));   /* jmp DONE */
}
/* B 열린 쓰기 꼬리 놓기 — 느린 분기 자리를 `xs` 에 잇고, nbytes 자리를 등록한다 (`jit_emit_res_tail_open` 과 같은 규칙). */
static void jit_mem_b_place_wo(jit_emit_t *e, int i, BOOLEAN z0m, UINT32 *xs, int *nxs)
{
    jlink_host_t H;
    UINT32 ex[JLINK_MAX_EXIT]; int n = 0;
    const jlink_frag_t *st = z0m ? &g_jit_res_tail_b_wo_m[i] : &g_jit_res_tail_b_wo[i];   /* §z0-merge */
    __builtin_memset(&H, 0, sizeof H);
    H.exits = ex; H.nexits = &n;
    if (!jlink_place(e, st, &H, 0u)) jit_strict_die("B 쓰기 꼬리 놓기", g_jlink_place_why ? g_jlink_place_why : "-");
    for (int q = 0; q < n; q++) xs[(*nxs)++] = ex[q];
}
/* §insn-bound — B 머리의 최악 길이를 «내서» 잰다 (PE 게이트 · 스택/a16/a32 · add · R8+ 레지스터). */
static void jit_mem_b_head_measure(void)
{
    UINT8 save = g_xlate_mode;
    UINT32 mx = 0;
    g_xlate_mode = JIT_MODE_PE; jit_xc_fill();
    for (int s = 0; s < 6; s++)
        for (int wr = 0; wr < 2; wr++)
            for (int a = 0; a < 3; a++) {
                jea_t J; UINT32 xs[4]; int nx = 0;
                jit_emit_t e = { g_jbody_buf, 0, (UINT32)sizeof g_jbody_buf, 0, 0 , 0 };
                __builtin_memset(&J, 0, sizeof J);
                J.base = 5u; J.index = 7u; J.shift = 3u; J.disp = 0x12345678; J.seg = (UINT8)s; J.w = 8u;
                J.a32 = (a == 0) ? 0u : (a == 1) ? 1u : JEA_A32_STACK; J.add = JR_R10;
                je_u8(&e, 0x51);
                if (jit_emit_res_ea_head_b(&e, &J, (BOOLEAN)wr, xs, &nx, FALSE) == 0 && e.len > mx) mx = e.len;
                e.len = 0; nx = 0; je_u8(&e, 0x51);
                if (jit_emit_res_ea_head_b(&e, &J, (BOOLEAN)wr, xs, &nx, TRUE) == 0 && e.len > mx) mx = e.len;
            }
    g_xlate_mode = save; jit_xc_fill();
    g_mem_b_head_max = mx;
}

/* 잔류 «앞» 구멍 — recipe 0 + JIT_MEMF_RES.  RSI ← 호스트 포인터 | &scratch. */
#include "jit_stub2.inc"   /* §stub2 — 메모리 접근 스텁 (DESIGN-STUB2) */
/* §xc — 번역 문맥 표를 채운다.  규칙은 블록 자리 스텁 · `jit_stub_ok` (스텁) · `jit_win_frag_on` (창) ·
 *   `jit_mem_b_use` (B 닫힘) 의 블록 상수 몫 그대로다. */
static void jit_xc_fill(void)
{
    static const UINT8 ws[5] = { 1u, 2u, 4u, 6u, 8u };
    const UINT8 m = g_xlate_mode;
    /* 입력이 지난 번과 같으면 표도 같다 (DESIGN-JIT-EMIT-C §9.16) — 모드 바이트 · 창 · 아래 판정이 읽는 전역 전부 */
    {   static UINT64 last_ = ~0ull;
        const UINT64 key = (UINT64)m | (UINT64)g_win_xl << 8 | (UINT64)(g_win_on != 0) << 9 | (UINT64)(g_mem_stat != 0) << 10
                         | (UINT64)(g_load_native_off != 0) << 11 | (UINT64)(g_jit_store_native_off != 0) << 12 | (UINT64)jit_stub_on() << 13
                         | (UINT64)(g_dev_stat != 0) << 14 | (UINT64)(g_mem_b != 0) << 15 | (UINT64)(UINT32)g_jrr_mode << 16;
        if (key == last_) return;
        last_ = key;
    }
    const BOOLEAN rd_b = !g_mem_stat && !JIT_HAS_AC(m) && !g_load_native_off;   /* B 판 읽기가 서는 블록 */
    const BOOLEAN all_b = rd_b && !g_jit_store_native_off;
    const BOOLEAN on = jit_stub_on();
    const BOOLEAN stub_on = g_win_on && all_b, win = g_win_xl && all_b;
    for (unsigned s = 0; s < 6u; s++) {
        const BOOLEAN dseg = (s == VM_SEG_ES || s == VM_SEG_SS || s == VM_SEG_DS);
        const UINT8 gsh = (UINT8)((JIT_IS_FLAT(m) && dseg) ? 0u : (JIT_IS_ZD(m) && dseg) ? 2u : (JIT_IS_Z0(m) && dseg) ? 1u : 3u);
        g_xc.gsh[s] = gsh;
        g_xc.flb[s] = jit_stub_flbits((UINT8)s);
        for (unsigned wi = 0; wi < 5u; wi++) {
            const BOOLEAN w124 = ws[wi] <= 4u;
            const BOOLEAN st1 = on && stub_on && w124;
            g_xc.rd[s][wi] = (UINT8)((st1 ? XC_ST1 | XC_ST2 : 0u) | (win ? XC_WIN : 0u) | (rd_b ? XC_BC : 0u));
            for (unsigned r = 0; r < 2u; r++)                      /* 쓰기 · RMW */
                g_xc.wr[r][s][wi] = (UINT8)((st1 ? XC_ST1 | XC_ST2 : 0u) | (win ? XC_WIN : 0u) | (all_b ? XC_BC : 0u));
        }
    }
    for (unsigned wi = 0; wi < 5u; wi++) g_xc.dev[wi] = (UINT8)(jit_dev_first_ok(ws[wi], FALSE) && jit_dev_direct_ok());
    g_xc.pe = (m & JIT_MODE_PE) ? 1u : 0u;
    g_xc.v86 = (UINT8)((m & (JIT_MODE_PE | JIT_MODE_VM)) == (JIT_MODE_PE | JIT_MODE_VM));
    for (unsigned s = 0; s < 6u; s++)
        g_xc.uhi[s] = (UINT8)(g_xc.v86 || ((JIT_IS_EU32(m) || JIT_IS_EU16(m)) && (s == VM_SEG_ES || s == VM_SEG_SS || s == VM_SEG_DS)));
    g_xc.cpl3 = (m & JIT_MODE_CPL3) ? 1u : 0u;
    g_xc.zdw = (UINT8)(JIT_IS_ZDW(m) && win);
    g_xc.stkf = !JIT_IS_SS32B0(m);
    g_xc.inl = (UINT8)(on && g_win_xl);
    g_xc.sf2 = g_mem_b ? 1u : 2u;
    g_xc.nmb = (UINT8)!g_mem_b;
}

/* ══ ★★§mat-hole — 읽기 재료 접근 헬퍼 (2026-10-04, 사용자 설계) ═══════════════════════════════════════════════════════
 * 계약: 들어올 때 = 레시피 0(mem_read) 의 주소 재료 + «재료» (구멍 바로 뒤 `[rsi]` 접근 한 명령 — 값 구멍이 채워진 사본).  나갈 때 =
 *   그 명령이 게스트 [lin, lin+w) 를 읽은 결과 (본문은 재료 «뒤» 로 이어진다).  접근 헬퍼가 재료를 어디에 몇 번 놓을지 정한다:
 *     창    — 꼬리(자리 nop8 · [pop rcx]) 뒤에 `gs`·재료 하나 = 빠른 길이자 폴트 자리 (재시작 = 구멍 머리).  착지(kind 2)는
 *             읽기 스텁 뒤 «gs 없는» 재료 사본을 RSI(호스트 포인터 · scratch)로 돌리고 재료 너머로.
 *     비-창 — 닫힌 읽기 구멍(TLB 꼬리) 뒤에 재료 그대로. */
UINT64 g_mat_hole_n[6];                                       /* 읽기 창 · 비-창 · 쓰기 창 · 비-창 · x87 창 · 비-창 (번역 시간 누적) */
#include "jem_macc.inc"   /* 메모리 접근 헬퍼 (emit/macc.jem) */
static BOOLEAN jit_emit_res_front_j(jit_emit_t *e,
                                    const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf)
{
    /* ★⑤ — 닫힌 모양은 «읽기» 전용이다.  쓰기 부류는 컴파일러가 DUP 로 세 구멍(열린 앞·중간·뒤)을 낸다. */
    if (memf & (JIT_MEMF_STORE | JIT_MEMF_RMW)) { g_jlink_place_why = "res-front-j: 쓰기 부류는 열린 모양이어야 한다"; return FALSE; }
    if (J->w != 1u && J->w != 2u && J->w != 4u && J->w != 6u && J->w != 8u) return FALSE;   /* ★6(먼 포인터)·8(cmpxchg8b) 도 — 꼬리는 폭 일반, 겹은 lmem 이 6/8 을 안다, 본문이 [rsi]/[rsi+4] 로 읽는다 */
    if (jit_mem_b_use(e, J, FALSE)) { jit_strict_die("res-front-j", "B 판 블록의 닫힌 읽기는 jem `ma_rd` 가 다 고른다"); return FALSE; }
    /* A 판 — 몸은 jem `a_rd` (emit/macc.jem).  EA 머리 자격 (집 · shift) 과 느린 팔 자격은 여기서 본다. */
    const UINT8 hb = (J->base  != 0xFFu && J->base  < 8u) ? g_jit_reg_home[J->base]  : JR_NONE;
    const UINT8 hi = (J->index != 0xFFu && J->index < 8u) ? g_jit_reg_home[J->index] : JR_NONE;
    if ((J->base != 0xFFu && hb == JR_NONE) || (J->index != 0xFFu && hi == JR_NONE) || J->shift > 3u) {
        g_jlink_place_why = "res-front-j: EA 머리를 못 냈다"; return FALSE; }
    if (e->host_stack != 0u || !jit_res_proc_ok(J, memf)) jit_strict_die("잔류 느린 팔 proc 자리", "A 판 닫힌 읽기");
    const unsigned wi = jit_proc_wi(J->w), pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u, cpl3 = (g_xlate_mode & JIT_MODE_CPL3) ? 1u : 0u;
    const BOOLEAN dseg = (J->seg == VM_SEG_ES || J->seg == VM_SEG_SS || J->seg == VM_SEG_DS);
    const BOOLEAN fast = jit_ac_w_ok(J->w), dd = jit_dev_direct_ok();
    const BOOLEAN dv = fast && jit_dev_first_ok(J->w, FALSE);
    const UINT64 devpr = !dv ? 0u : dd ? (UINT64)(UINTN)jit_dev_thunk_get(wi, 0u, (memf & JIT_MEMF_NOVAR) ? 1u : 0u)
                                       : (UINT64)(UINTN)jit_proc_addr_mem_dev(wi, J->seg, 0u, pe);
    return jem_a_rd_tab[J->seg][pe][cpl3][g_mem_stat ? 1u : 0u](e, (J->a32 == JEA_A32_STACK) ? 2u : J->a32 ? 1u : 0u, J->base, J->index, J->shift, J->disp, J->add,
            (UINT8)(hb != JR_NONE), (UINT8)(hi != JR_NONE), (UINT8)(J->disp >= -128 && J->disp <= 127),
            (UINT8)((hb != JR_NONE && hb >= 8u) || (hi != JR_NONE && hi >= 8u)), (UINT8)(J->a32 != 0u), J->w,
            (UINT8)!(JIT_IS_FLAT(g_xlate_mode) && dseg), (UINT8)fast, (UINT8)(fast && JIT_HAS_AC(g_xlate_mode) && J->w >= 2u),
            (UINT8)(g_load_native_off != 0u), (UINT8)dv, (UINT8)dd, k,
            (UINT64)(UINTN)jit_proc_addr_mem_get(wi, J->seg, (memf & JIT_MEMF_RMW) ? 1u : 0u, pe), devpr,
            (UINT32)JIT_PROCSHELL_DISP(JIT_SHELL_IX(*flags_live, memf)));
}

/* 읽기 — jem `ma_rd` 가 못 고른 길 (A 판 블록): 닫힌 앞 구멍 (`a_rd`) + 재료 */
static BOOLEAN jit_emit_res_read_fb(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf, const jlink_material_t *m)
{
    if (!g_win_cnt_off) g_mat_hole_n[1]++;
    if (!jit_emit_res_front_j(e, J, k, flags_live, memf)) return FALSE;
    (void)jlink_mat_put(e, m, FALSE);
    return !e->overflow;
}
static BOOLEAN jit_emit_res_read_mat(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf,
                                     const jlink_material_t *m, UINT8 wfa, UINT8 wfl, BOOLEAN core, BOOLEAN defer)
{
    /* 길 고르기 = jem `ma_rd` (emit/macc.jem — 블록 상수 몫은 §xc 표의 축).  못 고른 길 (A 판) 만 여기서: front_j.
     *   `core` = 꼴의 재료 구멍 (블록 자리 스텁을 먼저 본다) · 창 꼴은 한 명령 재료만 (그 명령이 폴트 자리). */
    const unsigned wi = jit_proc_wi(J->w);
    UINT8 fb = 1u;
    if ((J->w == 1u || J->w == 2u || J->w == 4u || J->w == 6u || J->w == 8u) && J->seg < 6u) {
        jlink_material_t t_;
        const jlink_material_t *mr = jit_mat_r11(m, &t_);
        fb = 0u;
        if (!jem_ma_rd_tab[g_xc.rd[J->seg][wi]](e, J->a32, J->base, J->index, J->shift, J->disp, J->add, J->seg, J->w, (UINT8)wi, k,
                                                (UINT8)JIT_SHELL_IX(*flags_live, memf), (UINT8)JIT_SHELL_IX(1u, memf), *flags_live,
                                                (UINT8)core, (UINT8)defer, wfa, wfl, m, mr, &fb)) return FALSE;
        if (fb == 0u) return !e->overflow;
        if (fb == 3u) return FALSE;
    }
    return jit_emit_res_read_fb(e, J, k, flags_live, memf, m);
}

/* ══ ★§mat-hole — 쓰기 · RMW 재료 접근 헬퍼 (2026-10-05, 사용자 설계).  구멍 하나 = 재료 (본문 한 명령) — 착지 · 커밋까지 이 헬퍼가 낸다.
 *   빠른 길: 열린 앞 판정 (창은 재료가 폭 전체를 쓰면 — 구멍이 고른다) + 재료 (창이면 gs = 폴트 자리).
 *   착지: 옛 중간 구멍의 느린 길 (스텁 · 장치) + 재료 사본 (scratch — gs 없이) + 옛 뒤 구멍의 커밋.  창 꼴의 join 은 자기 재료
 *   사본 뒤 done 으로 (`jit_emit_res_join`).
 *   재료 뒤 게스트 플래그: 재료가 세우면(`wfl` 비트 6 — 컴파일러가 적는다) 산다, 아니면 앞 구멍 때 그대로. */
/* 쓰기 · RMW — jem `ma_wr` 가 못 고른 길: A 판 블록 (`a_wr` 한 줄기) */
static BOOLEAN jit_emit_res_write_fb(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf,
                                     const jlink_material_t *m, UINT8 wfa, UINT8 wfl, BOOLEAN defer, BOOLEAN reload)
{
    UINT8 fl2;
    if (!jit_mem_b_use(e, J, TRUE)) {                           /* A 판 — jem `a_wr` 한 줄기 (emit/macc.jem) */
        const UINT8 hb = (J->base  != 0xFFu && J->base  < 8u) ? g_jit_reg_home[J->base]  : JR_NONE;
        const UINT8 hi = (J->index != 0xFFu && J->index < 8u) ? g_jit_reg_home[J->index] : JR_NONE;
        if (J->w != 1u && J->w != 2u && J->w != 4u && J->w != 6u && J->w != 8u) return FALSE;
        if (e->ro_open) { g_jlink_place_why = "res-front-open: 앞 구멍이 이미 열려 있다"; return FALSE; }
        if ((J->base != 0xFFu && hb == JR_NONE) || (J->index != 0xFFu && hi == JR_NONE) || J->shift > 3u) {
            g_jlink_place_why = "res-front-open: EA 머리를 못 냈다"; return FALSE; }
        if (!jit_res_proc_ok(J, memf)) { g_jlink_place_why = "res-front-open: proc 자격 밖"; return FALSE; }
        const unsigned wi = jit_proc_wi(J->w), pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u, cpl3 = (g_xlate_mode & JIT_MODE_CPL3) ? 1u : 0u;
        const unsigned rmw = (memf & JIT_MEMF_RMW) ? 1u : 0u;
        const BOOLEAN dseg = (J->seg == VM_SEG_ES || J->seg == VM_SEG_SS || J->seg == VM_SEG_DS);
        const BOOLEAN fast = jit_ac_w_ok(J->w), dd = jit_dev_direct_ok();
        const BOOLEAN dv = fast && jit_dev_first_ok(J->w, TRUE);
        const UINT8 nv = (memf & JIT_MEMF_NOVAR) ? 1u : 0u;
        fl2 = (wfl & 0x40u) ? 1u : *flags_live;
        const UINT64 devpr = (!dv || !rmw) ? 0u : dd ? (UINT64)(UINTN)jit_dev_thunk_get(wi, 1u, nv) : (UINT64)(UINTN)jit_proc_addr_mem_dev(wi, J->seg, 1u, pe);
        if (!jem_a_wr_tab[J->seg][pe][cpl3][g_mem_stat ? 1u : 0u][rmw](e, (J->a32 == JEA_A32_STACK) ? 2u : J->a32 ? 1u : 0u, J->base, J->index, J->shift,
                J->disp, J->add, (UINT8)(hb != JR_NONE), (UINT8)(hi != JR_NONE), (UINT8)(J->disp >= -128 && J->disp <= 127),
                (UINT8)((hb != JR_NONE && hb >= 8u) || (hi != JR_NONE && hi >= 8u)), (UINT8)(J->a32 != 0u), J->w,
                (UINT8)!(JIT_IS_FLAT(g_xlate_mode) && dseg), (UINT8)fast, (UINT8)(fast && JIT_HAS_AC(g_xlate_mode) && J->w >= 2u),
                (UINT8)(g_jit_store_native_off || g_load_native_off), (UINT8)dv, (UINT8)dd, (UINT8)defer, (UINT8)reload, fl2, k, je_exit_v(k, FALSE),
                (UINT64)(UINTN)jit_proc_addr_mem_put_front(wi, J->seg, rmw, pe), (UINT64)(UINTN)jit_proc_addr_mem_put_back(wi, J->seg, defer ? 1u : 0u, pe),
                devpr, (dv && dd) ? (UINT64)(UINTN)jit_dev_thunk_put(wi, nv) : 0u,
                (UINT32)JIT_PROCSHELL_DISP(JIT_SHELL_IX(*flags_live, memf)),
                (UINT32)JIT_PROCSHELL_DISP(JIT_SHELL_IX(fl2, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES | (memf & JIT_MEMF_NOVAR)))), m)) return FALSE;
        *flags_live = fl2;
        if (!g_win_cnt_off) g_mat_hole_n[3]++;
        return !e->overflow;
    }
    /* B 판 블록의 쓰기는 jem `ma_wr` 가 다 고른다 (`XC_BC` = 이 판정의 블록 상수 몫 · 폭 · 세그는 부른 쪽이 거른다) */
    g_jlink_place_why = "res-write-fb: B 판 쓰기가 jem ma_wr 밖으로 왔다";
    return FALSE;
}

/* `reload` — 재료의 값 레지스터가 R11 이고 값이 STRWVAL 칸에 있다 (손 레시피 — 스택 쓰기 · 문자열 쓰기): 착지 사본 앞에서
 *   (느린 길이 R11 을 깼다), 그리고 창이 아니면 빠른 사본 앞에서도 (TLB 꼬리가 깬다) 칸에서 되올린다. */
static BOOLEAN jit_emit_res_write_mat(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf,
                                      const jlink_material_t *m, UINT8 wfa, UINT8 wfl, BOOLEAN defer, BOOLEAN reload, BOOLEAN core)
{
    /* 길 고르기 = jem `ma_wr` (emit/macc.jem — 블록 상수 몫은 §xc 표의 축).  못 고른 길 (A 판 — jem `a_wr`) 만 여기서.
     *   `core` = 꼴의 재료 구멍 (블록 자리 스텁을 먼저 본다) · 부른 쪽이 스텁 판을 이미 물었으면 그 r11 꼴 (`g_stub_pre`). */
    UINT8 fl2;
    const jlink_material_t *pre_ = g_stub_pre;
    g_stub_pre = (const jlink_material_t *)0;
    if ((J->w == 1u || J->w == 2u || J->w == 4u || J->w == 6u || J->w == 8u) && J->seg < 6u) {
        const unsigned wi = jit_proc_wi(J->w);
        const unsigned rmw = (memf & JIT_MEMF_RMW) ? 1u : 0u;
        const UINT8 p = g_xc.wr[rmw][J->seg][wi];
        jlink_material_t t_;
        const jlink_material_t *mr = jit_mat_r11(m, &t_), *so = pre_ ? pre_ : mr;
        const BOOLEAN cover = (wfa & JE_WFA_SELF) != 0u || ((wfa & 0xFu) == J->w && (wfa & JE_WFA_WR) != 0u);
        const UINT8 wn = (UINT8)((p & XC_WIN) && cover);
        fl2 = (wfl & 0x40u) ? 1u : *flags_live;
        UINT8 fb = 0u;
        if (!jem_ma_wr_tab[p][rmw](e, J->a32, J->base, J->index, J->shift, J->disp, J->add, J->seg, J->w, (UINT8)wi, k,
                                    (UINT8)JIT_SHELL_IX(*flags_live, memf), (UINT8)JIT_SHELL_IX(fl2, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES | (memf & JIT_MEMF_NOVAR))),
                                    fl2, (UINT8)core, (UINT8)defer, (UINT8)reload, wfa, wfl, m, mr, so, (UINT8)(pre_ != 0),
                                    (UINT8)(so && stub_mat_is_r11_ident(so, wi)), wn, flags_live, &fb)) return FALSE;
        if (fb == 0u) return !e->overflow;
        if (fb == 3u) return FALSE;
    }
    return jit_emit_res_write_fb(e, J, k, flags_live, memf, m, wfa, wfl, defer, reload);
}

/* ══ ★★§res-dup — 쓰기 부류 잔류 접근의 «세 구멍» 모양 (DESIGN-PROC §12, 2026-09-21 ④) — proc 굽기 (C 레시피 `jpr_*`) 의 모양이다.
 *   블록 번역의 쓰기는 jem 한 줄기 (`ma_wr` → `b_wr` · `acc_*` · A 판 `a_wr`) 로 낸다 (DESIGN-JIT-EMIT-C §9.13). */

/* ★★재배치 심볼 목록 — **proc 방출 함수보다 «앞»** 이어야 한다 (proc 이 `JSYM_ADDR`
 *   로 겹 주소를 굽는다). */
#include "jit_syms.inc"

/* ★`jit_link_host.inc` 가 부른다.  정의는 아래 §native x87 이지만 이 include 가 먼저 온다. */
static void jit_emit_fpblock_prologue(jit_emit_t *e, UINT32 k, UINT8 flags_live, UINT8 mmx);
#include "jit_proc_rcp.inc"   /* proc 굽기 · 고정 스텁의 메모리 접근 레시피 (C — jem 을 부르지 않는다) */
#include "jit_link_host.inc"
#include "jit_plan.inc"    /* §one-pass — 명령 레코드 */

/* ══ §proc — DSL 로 쓰는 겹 (docs/cpu/dsl/DESIGN-PROC.md) ═══════════════════════════════════════════════
 *
 * 생성물(`dsl_memslow_emit.inc`)은 «루틴 하나의 바이트를 내는 emitter» 표다.  여기서 부팅에 한 번 구워
 * 스텁 페이지 뒤에 두고, 블록의 읽기 느린 팔은 `mov edi,k ; movabs r11,proc ; call [rbp+셸]` 로 부른다.
 * 셸(손 코드 2 벌, flags_live)이 proc 을 부르고 결과를 출구 모양(RSI=&scratch · RDI=0 · 집 산 채)
 * 으로 맞추며, 실패면 k 로 bail 한다.  잎 둘은 아래 — 둘 다 `nofile`(레지스터 파일을 안 읽는다).
 * ★규약 검증 = markverify sweep (접근은 느린 길을 밟는다). */
_Static_assert(TLB_N == 4096u, "memslow.dsl 의 TLB_MASK(4095) 가 TLB_N 과 다르다");
/* ★잎 반환 규약 (⑤, 2026-09-21): SysV 두-워드 구조체 = RAX(값 64 비트) : RDX(상태 0 정상 · 1 join · 2 실패).
 *   전(④)에는 RAX 의 상위 두 비트가 상태였는데 폭 6/8 의 값이 안 들었다.  proc.py `leaf_call` 이 `mov rsi,rax ; mov edi,edx`. */
typedef struct { UINT64 v; UINT64 st; } leaf_ret_t;
#define LEAF_OK(v)   ((leaf_ret_t){ (v), 0ull })
#define LEAF_JOIN(p) ((leaf_ret_t){ (UINT64)(UINTN)(p), 1ull })
#define LEAF_FAIL    ((leaf_ret_t){ 0ull, 2ull })
/* 잎 ① — 정본 C 그대로.  wsw = w | seg<<8 | wr<<16.  §mem-stat 의 «이유» 는 여기(잎 입구)서 센다 — 항목이 아직 채우기 전. */
JIT_ABI leaf_ret_t leaf_slow_get(jit_cpu_t *c, UINT32 off, UINT32 wsw)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    UINT64 out = 0;
    UINT8 seg = (UINT8)((wsw >> 8) & 0xFFu); UINT32 w = wsw & 0xFFu; BOOLEAN wr = (BOOLEAN)((wsw >> 16) & 1u);
    if (g_mem_stat) mem_stat_note_lin(c, (UINT32)(c->seg[seg].base + off), w, wr);
    if (!lmem_get_core(c, seg, w, (UINT64)off, &out, wr)) return LEAF_FAIL;
    return LEAF_OK(out);
}
/* 잎 ③ — proc 의 `raise`: 옛 느린 길과 같은 겹(`pm_fault`)으로 적는다. */
JIT_ABI void leaf_raise(jit_cpu_t *c, UINT32 lin, UINT32 vec, INT32 err)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    (void)c; (void)lin;
    pm_fault((UINT8)vec, (UINT16)(err & 0xFFFF));
}
/* 잎 ② — 장치 프레임: PG 면 PTE 되읽기(EMM386 리맵 정직성, `tlb_ad_fresh`) → 항목의 영역으로 «한 번». */
JIT_ABI leaf_ret_t leaf_dev_get(jit_cpu_t *c, tlb_ent_t *t, UINT32 lin, UINT32 off, UINT32 wsw)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    UINT32 w = wsw & 0xFFu; BOOLEAN wr = (BOOLEAN)((wsw >> 16) & 1u);
    if (g_mem_stat) mem_stat_note_lin(c, lin, w, wr);
    if ((c->cr0 & (1ull << 31)) && !tlb_ad_fresh_pub(t, wr)) return leaf_slow_get(c, off, wsw);   /* 낡음 → 정본이 다시 푼다 */
    if (t->wgen != g_pte_gen) tlb_dev_rewatch(t);            /* §pte-watch — 검증됐다 (PG=0 은 PTE 가 없다) */
    UINT32 gpa = (t->frame | (lin & 0xFFFu)) & g_a20_mask;
    jit_dev_enter();
    UINT64 v = mmio_region_read(t->region, gpa, w == 8u ? 4u : w);
    if (w == 8u) v |= (UINT64)mmio_region_read(t->region, gpa + 4u, 4u) << 32;   /* ★§dev-m64 — dword 두 주기 */
    jit_dev_leave();
    return LEAF_OK(v);
}
/* ── ★§res-dup ④ — 쓰기 잎 셋 (DESIGN-PROC §12).  반환 = leaf_ret_t (위).  join = 값이 호스트 포인터 — 부른 자리가 본문 A 로
 *   되돌아가 «빠른 길처럼» 쓴다.  wsw 비트 17 = defer. */
/* 잎 ④ — 일반 put: 정본 `lmem_put_core` + `selfmod_note` (옛 뒤 스텁 `jit_res_put_j` 그대로).  뒤 proc 이 부른다. */
JIT_ABI leaf_ret_t leaf_slow_put(jit_cpu_t *c, UINT32 off, UINT32 wsw, UINT64 val)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    UINT8 seg = (UINT8)((wsw >> 8) & 0xFFu); UINT32 w = wsw & 0xFFu;
    if (g_mem_stat) mem_stat_note_lin(c, (UINT32)(c->seg[seg].base + off), w, TRUE);
    if (!lmem_put_core(c, seg, w, (UINT64)off, val)) return LEAF_FAIL;
    {   /* §pte-watch — 코드 페이지 항목(§smc-guard 3b: 호스트 포인터 + 영역, 쓰기 태그 P|DEV)의 감시 세대를 여기서도 다시 건다.
         *   장치 잎(`leaf_dev_get`/`leaf_dev_put`)만 다시 걸었고 코드 페이지 쓰기는 `leaf_dev_put` 이 이 잎으로 넘기므로, `g_pte_gen` 이
         *   오른 뒤로는 항목이 다시 채워질 때까지 세대 검사에서 빗나가 §sg-fast(쓰기 썽크)를 못 탔다 — Win95 부팅·쉬기 한 판에
         *   이 잎 314 만 번 중 304 만 번.  고친 뒤 쉬는 Win95 vCPU 73.3 → 70.7 M 사이클/s (3 쌍 모두,
         *   bench-results/20261013-stub2 wgen-*).  규칙은 장치 잎과 같다: PG 면 PTE 되읽기(`tlb_ad_fresh`)로 검증한 뒤에만. */
        const UINT32 lin_ = (UINT32)(c->seg[seg].base + off);
        tlb_ent_t *te = &g_tlb[TLB_IDX(lin_ >> 12)];
        if (te->wgen != g_pte_gen && te->valid && te->tag == (lin_ >> 12) && te->hostpg && te->region
                && (!(c->cr0 & (1ull << 31)) || tlb_ad_fresh_pub(te, TRUE)))
            tlb_dev_rewatch(te);
    }
    return selfmod_note((BOOLEAN)!((wsw >> 17) & 1u)) ? LEAF_OK(0) : LEAF_FAIL;
}
/* 잎 ⑤ — 장치 프레임 put: PTE 되읽기(`tlb_ad_fresh`) → 항목의 영역으로 «한 번» → selfmod_note.  낡았으면 정본. */
JIT_ABI leaf_ret_t leaf_dev_put(jit_cpu_t *c, tlb_ent_t *t, UINT32 lin, UINT32 off, UINT32 wsw, UINT64 val)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    UINT32 w = wsw & 0xFFu;
    if (g_mem_stat) mem_stat_note_lin(c, lin, w, TRUE);           /* 읽기 잎(leaf_dev_get)과 같은 자리 — 장치 쓰기도 센다 */
    /* ★t 는 앞 proc 이 KEEP 에 남긴 «칸» 이다 — 그 뒤에 칸이 다시 채워졌을 수 있다: RMW 의 읽기 잎이 낡은 장치 항목을
     *   발견해 죽이고 정본 길(`leaf_slow_get`)이 같은 칸을 새 변환(RAM)으로 채운다.  그 칸을 장치로 믿으면 region=NULL
     *   을 부른다 (tcpudevw rmw16 이 세그폴트로 물었다 — EMM386 리맵은 늘 문자열 명령이 먼저 잡아 가려져 있었다).
     *   «이 페이지의 장치 항목» 이 아니면 정본 길로. */
    if (!t->valid || t->hostpg || !t->region || t->tag != (lin >> 12)) return leaf_slow_put(c, off, wsw, val);
    if ((c->cr0 & (1ull << 31)) && !tlb_ad_fresh_pub(t, TRUE)) return leaf_slow_put(c, off, wsw, val);
    if (t->wgen != g_pte_gen) tlb_dev_rewatch(t);            /* §pte-watch */
    UINT32 gpa = (t->frame | (lin & 0xFFFu)) & g_a20_mask;
    jit_dev_enter();
    if (w == 8u) {                                           /* ★§dev-m64 — dword 두 주기 (아래 먼저) */
        mmio_region_write(t->region, gpa,      4u, (UINT32)val);
        mmio_region_write(t->region, gpa + 4u, 4u, (UINT32)(val >> 32));
    } else
        mmio_region_write(t->region, gpa, w, (UINT32)val);
    jit_dev_leave();
    jit_last_store(gpa, w);
    /* ★자기수정 판정(`selfmod_note`)을 안 한다 — 장치 프레임(hostpg 없음)에는 번역된 블록이 설 수 없다 (번역도
     *   드라이버 디스패치도 호스트 포인터가 있어야 한다).  DOSBox 가 VGA 페이지에 PFLAG_NOCODE 를 다는 것과 같은
     *   사실이다.  §mem-stat 판(JIT_STATS=mem)에서는 그 불변식을 실제로 확인한다. */
    if (__builtin_expect(g_mem_stat, 0)) {
        const jit_block_t *b = jit_cur_block();
        if (b && jit_block_covers(b, gpa))
            serial_printf("[jit] ★장치 쓰기가 지금 블록을 덮는다 gpa=%x — 장치 프레임에 코드가 있다는 가정이 깨졌다\n",
                          (UINT64)gpa);
    }
    return LEAF_OK(0);
}
/* 잎 ⑥ — RAM 프레임(항목이 쓰기 가능이라 판정된 뒤): 꼬리가 «제자리에서» 하던 저장 전 의무를 한 벌로 한다 —
 *   스탬프·desc 라인(`dc_note_write`) · 자기 블록 판정.  자기 블록이 아니면 **join**(호스트 포인터) — 본문 A 가
 *   진짜 RAM 에 쓴다.  자기 블록이면 «일반» 으로(뒤 proc 이 put 하고 bail — 저장이 끝난 뒤에야 블록을 떠난다).
 *   네이티브 저장이 꺼져 있으면(워치포인트·기록기) 깔때기가 봐야 하므로 언제나 일반.  `rmw` 면 일반 판이 읽은 값을
 *   낸다 (본문 B 가 그 위에서 계산한다).  ★규칙의 둘째 사본이 아니다 — `dc_note_write`·`selfmod_note` 의 판정 그대로. */
JIT_ABI leaf_ret_t leaf_ram_put(jit_cpu_t *c, tlb_ent_t *t, UINT32 lin, UINT32 w, UINT32 rmw)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    UINT32 gpa = t->frame | (lin & 0xFFFu);
    UINT8 *p = t->hostpg + (lin & 0xFFFu);
    if (g_mem_stat) mem_stat_note_lin(c, lin, w, TRUE);
    if (!g_jit_store_native_off) {
        const jit_block_t *b = jit_cur_block();
        dc_note_write(gpa, w);
        jit_last_store(gpa, w);
        if (!(b && jit_write_hits_cur_block(gpa, w))) return LEAF_JOIN(p);   /* join — 본문 A 가 진짜 RAM 에 쓴다 */
    }
    if (!rmw) return LEAF_OK(0);
    if (w == 1u) return LEAF_OK(*p);
    if (w == 2u) return LEAF_OK(*(const UINT16 *)p);
    return LEAF_OK(*(const UINT32 *)p);
}
#include "dsl_memslow_emit.inc"
static UINT8 *g_dsl_proc_mem_get_addr[DSL_PROC_MEM_GET_N];
static UINT8 *g_dsl_proc_mem_put_front_addr[DSL_PROC_MEM_PUT_FRONT_N];
static UINT8 *g_dsl_proc_mem_put_back_addr[DSL_PROC_MEM_PUT_BACK_N];
static UINT8 *jit_proc_addr_mem_get(unsigned wi, unsigned seg, unsigned wr, unsigned pe)
{ return g_dsl_proc_mem_get_addr[DSL_PROC_MEM_GET_IDX(wi, seg, wr, pe)]; }
static UINT8 *jit_proc_addr_mem_put_front(unsigned wi, unsigned seg, unsigned rmw, unsigned pe)
{ return g_dsl_proc_mem_put_front_addr[DSL_PROC_MEM_PUT_FRONT_IDX(wi, seg, rmw, pe)]; }
static UINT8 *jit_proc_addr_mem_put_back(unsigned wi, unsigned seg, unsigned defer, unsigned pe)
{ return g_dsl_proc_mem_put_back_addr[DSL_PROC_MEM_PUT_BACK_IDX(wi, seg, defer, pe)]; }
static UINT8 *g_dsl_proc_mem_dev_addr[DSL_PROC_MEM_DEV_N];
/* ══ §dev-direct 썽크 — 폭 1·2·4 × (읽기 · RMW 읽기 · 쓰기) × var 대피 유무 (부팅에 한 벌) ═════════════════════════════
 * 규약 — 자리는 `movabs r11 ; call r11`:
 *   읽기  들어올 때 RSI = lin · RDI = &항목 (착지가 확정한 장치 항목)  → 나갈 때 RSI = 값.  RMW 면 KEEP[0] = lin · KEEP[2] = &항목.
 *   쓰기  들어올 때 RSI = 값 · KEEP[0] = lin · KEEP[2] = &항목 (표식 — 여기서 0 으로 소비)  → 나갈 때 EDI = 0.
 *   집(RAX·RCX·RDX)은 C 콜백 앞뒤로 psave 3..5 · var(R8~R10)는 `dead` 가 아니면 psave 0..2.  RDI·R11·플래그는 깬다.
 *   호출처 RSP ≡ 0 (mod 16) — 여기서 8 을 빼 C 호출 정렬을 맞춘다.
 * proc 과 다른 것: 내부 주소를 항목의 `ipage`(채울 때 센 (frame & A20) + 영역 delta)에서 바로 — frame·a20·delta 를 매 접근
 *   다시 세지 않는다.  ★장치 핸들러는 C 다 (2026-10-04, 사용자 결정): 영역의 C 콜백을 SysV 로 한 번. */
static UINT8 *g_dev_thunk_get_[3][2][2], *g_dev_thunk_put_[3][2];
static UINT8 *jit_dev_thunk_get(unsigned wi, unsigned wr, unsigned dead) { return g_dev_thunk_get_[wi][wr][dead]; }
static UINT8 *jit_dev_thunk_put(unsigned wi, unsigned dead)              { return g_dev_thunk_put_[wi][dead]; }
/* ══ ★§sg-fast — 코드 페이지 쓰기의 빠른 길 (쓰기 썽크 안, C 콜백 앞) ═══════════════════════════════════════════════════
 * 코드 페이지(§smc-guard 3b — 항목의 영역 = `g_sg_region`)의 쓰기는 장치 직행으로 `sg_cp_write` 에 간다.  그런데 그 쓰기의 대부분은
 * 블록이 없는 16 B 칸에 온다 (Win95 유휴: 61 % · 같은 값 24 % — bench-results/20261012-w95idle).  거기서 핸들러가 하는 일은
 * «저장» 뿐이다: `sg_note_write` 는 cover 합 0 이면 아무것도 안 하고, cover 0 이면 도는 블록도 그 바이트를 안 덮는다.  ∴ 썽크가
 * 집 대피·SysV 호출 «앞» 에서 같은 사실을 보고 맞으면 바로 저장하고 돌아간다:
 *   영역 == g_sg_region ∧ 쓴 칸(첫·끝) cover 0 ∧ 프레임이 §pte-watch·§ptw 감시가 아님 ∧ 페이지가 §6 «쉬는» 페이지가 아님
 * 하나라도 아니면 오늘 길(콜백) — 규칙은 핸들러 한 벌 그대로다.  §6 을 보는 이유: 쉬는 페이지의 쓰기는 핸들러가 페이지를 놓는다
 * (그 뒤 쓰기는 RAM 빠른 길).  같은 값 쓰기도 그냥 저장한다 (블록이 없는 칸이라 같은 값을 쓰는 것과 안 쓰는 것이 같다).
 * 들어올 때: RDI = &항목 · R9 = lin · RSI = 값 · R8~R10 은 대피됐거나 죽었다.  R8·R10·R11·플래그를 깬다. */
static BOOLEAN jit_sg_fast_ok(void)
{
    /* 전역을 [abs32] 로 짚는다 — non-PIE 빌드면 늘 2 GB 아래다 (§abs32) */
    return (UINT64)(UINTN)&g_cpw_pexec[(1u << 20) - 1u] < 0x7FFFFFFFull && (UINT64)(UINTN)&g_sg_d_fast < 0x7FFFFFFFull;
}
static void jit_emit_sg_fast_put(jit_emit_t *e, UINT8 w, BOOLEAN dead)
{
    UINT32 nrm[8], skip1, skip2; unsigned n = 0, q;
#define SGF_ABS32(a) je_u32(e, (UINT32)(UINTN)(a))
    je_u8(e, 0x4C); je_u8(e, 0x8B); je_u8(e, 0x1C); je_u8(e, 0x25); SGF_ABS32(&g_sg_region);   /* mov r11, [g_sg_region] */
    je_alu_rm(e, JALU_CMP, 8, JR_R11, JR_RDI, (int)offsetof(tlb_ent_t, region)); nrm[n++] = je_jcc_fwd(e, 0x5);
    je_mov_rr_w(e, 4, JR_R8, JR_R9); je_alu_ri(e, JALU_AND, 4, JR_R8, 0xFFFu);
    je_alu_rm(e, JALU_ADD, 4, JR_R8, JR_RDI, (int)offsetof(tlb_ent_t, ipage));             /* r8d = gpa (`sg_cp_write` 의 addr) */
    je_u8(e, 0x4C); je_u8(e, 0x8B); je_u8(e, 0x1C); je_u8(e, 0x25); SGF_ABS32(&g_sg_cover);    /* mov r11, [g_sg_cover] */
    je_mov_rr_w(e, 4, JR_R10, JR_R8); je_shift_ri(e, 5, 4, JR_R10, 4);
    je_u8(e, 0x66); je_u8(e, 0x43); je_u8(e, 0x83); je_u8(e, 0x3C); je_u8(e, 0x53); je_u8(e, 0x00);   /* cmp word [r11 + r10*2], 0 */
    nrm[n++] = je_jcc_fwd(e, 0x5);
    if (w > 1u) {                                                                             /* 끝 바이트의 칸 (페이지 안 — 착지 태그가 걸침을 걸렀다) */
        je_u8(e, 0x45); je_u8(e, 0x8D); je_u8(e, 0x50); je_u8(e, (UINT8)(w - 1u));            /* lea r10d, [r8 + w−1] */
        je_shift_ri(e, 5, 4, JR_R10, 4);
        je_u8(e, 0x66); je_u8(e, 0x43); je_u8(e, 0x83); je_u8(e, 0x3C); je_u8(e, 0x53); je_u8(e, 0x00);
        nrm[n++] = je_jcc_fwd(e, 0x5);
    }
    je_mov_rr_w(e, 4, JR_R10, JR_R8); je_shift_ri(e, 5, 4, JR_R10, 12);                       /* r10d = 프레임 번호 */
    je_u8(e, 0x4C); je_u8(e, 0x8B); je_u8(e, 0x1C); je_u8(e, 0x25); SGF_ABS32(&g_pte_framebits);
    je_test_rr(e, 8, JR_R11, JR_R11); skip1 = je_jcc_fwd(e, 0x4);
    je_u8(e, 0x4D); je_u8(e, 0x0F); je_u8(e, 0xA3); je_u8(e, 0x13);                          /* bt [r11], r10 */
    nrm[n++] = je_jcc_fwd(e, 0x2);
    je_patch_fwd(e, skip1);
    je_u8(e, 0x4C); je_u8(e, 0x8B); je_u8(e, 0x1C); je_u8(e, 0x25); SGF_ABS32(&g_ptw_bits);
    je_test_rr(e, 8, JR_R11, JR_R11); skip2 = je_jcc_fwd(e, 0x4);
    je_u8(e, 0x4D); je_u8(e, 0x0F); je_u8(e, 0xA3); je_u8(e, 0x13);
    nrm[n++] = je_jcc_fwd(e, 0x2);
    je_patch_fwd(e, skip2);
    /* §6 — epoch − pexec[pg] > SG_IDLE_EPOCHS 면 쉬는 페이지 (`sg_page_idle`) */
    je_u8(e, 0x44); je_u8(e, 0x8B); je_u8(e, 0x1C); je_u8(e, 0x25); SGF_ABS32(&g_cpw_epoch);  /* mov r11d, [g_cpw_epoch] */
    je_u8(e, 0x46); je_u8(e, 0x2B); je_u8(e, 0x1C); je_u8(e, 0x95); SGF_ABS32(g_cpw_pexec);   /* sub r11d, [r10*4 + g_cpw_pexec] */
    je_alu_ri(e, JALU_CMP, 4, JR_R11, SG_IDLE_EPOCHS); nrm[n++] = je_jcc_fwd(e, 0x7);
    /* 저장 — guest_pages[gpa >> 12] + (gpa & 0xFFF) (`sg_cp_write` 그대로) */
    je_u8(e, 0x4C); je_u8(e, 0x8B); je_u8(e, 0x1C); je_u8(e, 0x25); SGF_ABS32(&guest_pages);
    je_u8(e, 0x4F); je_u8(e, 0x8B); je_u8(e, 0x1C); je_u8(e, 0xD3);                          /* mov r11, [r11 + r10*8] */
    je_alu_ri(e, JALU_AND, 4, JR_R8, 0xFFFu);
    if (w == 2u) je_u8(e, 0x66);
    je_u8(e, 0x43); je_u8(e, w == 1u ? 0x88 : 0x89); je_u8(e, 0x34); je_u8(e, 0x03);          /* mov [r11 + r8], sil/si/esi */
    je_u8(e, 0x48); je_u8(e, 0xFF); je_u8(e, 0x04); je_u8(e, 0x25); SGF_ABS32(&g_sg_d_fast);  /* inc qword [g_sg_d_fast] */
    je_alu_rr(e, JALU_XOR, 4, JR_RDI, JR_RDI);                                                /* 쓰기 썽크의 나가는 규약: EDI = 0 */
    if (!dead) {
        je_load_d(e, JR_R8,  8, JR_BASE, JIT_PSAVE_DISP(0));
        je_load_d(e, JR_R9,  8, JR_BASE, JIT_PSAVE_DISP(1));
        je_load_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));
    }
    je_alu_ri(e, JALU_ADD, 8, JR_RSP, 8u);
    je_u8(e, 0xC3);
    for (q = 0; q < n; q++) je_patch_fwd(e, nrm[q]);                                         /* 오늘 길 */
#undef SGF_ABS32
}
static UINT8  *g_dev_thunk_at[18];
static UINT32  g_dev_thunk_cap[18];
BOOLEAN        g_hyb_thunk_count;                   /* §hyb-hvt — 썽크에 «HV 였다면 exit» 계수를 굽나 */
static void jit_emit_dev_thunk(jit_emit_t *e, unsigned wi, BOOLEAN put, BOOLEAN wr, BOOLEAN dead);
/* §hyb-live — 장치 직행 썽크 18 벌을 같은 자리에 다시 굽는다 (계수 켬 · 끔).  vCPU 가 JIT 밖 (루프 머리) 에서 부른다. */
void jit_dev_thunks_rebake(BOOLEAN count)
{
    if (!g_dev_thunk_at[0]) { g_hyb_thunk_count = count; return; }   /* 아직 안 구웠다 — 구울 때 이 값을 쓴다 */
    g_hyb_thunk_count = count;
    for (unsigned t_ = 0; t_ < 18u; t_++) {
        unsigned wi = t_ % 3u, kind = (t_ / 3u) % 3u, dead = t_ / 9u;
        jit_emit_t e = { g_dev_thunk_at[t_], 0, g_dev_thunk_cap[t_], 0, 0, 0 };
        jit_emit_dev_thunk(&e, wi, kind == 2u, kind == 1u, (BOOLEAN)dead);
        if (e.overflow) jit_strict_die("§hyb-live", "썽크를 다시 굽는데 자리가 모자라다 (자리 = 처음 구울 때 잰 두 꼴 중 긴 쪽)");
    }
    serial_printf("[hybrid] 장치 썽크 다시 구움 — 계수 %a\n", count ? "켬" : "끔");
}
static void jit_emit_hyb_count(jit_emit_t *e, BOOLEAN put)
{   /* §hyb-hvt 계수 (R9 = iaddr · R11 = 영역 · R10 · 플래그를 깬다) */
        UINT32 skip, tpr;
        je_u8(e, 0x45); je_u8(e, 0x89); je_u8(e, 0xCA);                                          /* mov r10d, r9d (iaddr) */
        je_u8(e, 0x45); je_u8(e, 0x2B); je_u8(e, 0x53); je_u8(e, (UINT8)MMIO_REGION_DELTA_OFF);   /* sub r10d, [r11 + delta] → gpa */
        /* ★§hyb-tpr (12-07) — HV 에선 §vapic 이 패치해 exit 이 없는 TPR (느린 길 hyb_meter_dev_slow 의 vapic_tpr_patchable 과 같은 판정).
         *   전엔 썽크가 이것을 exit 로 세어 XP xpwork 구간에 ~170 만 «HV 였다면 exit» 를 더했다.  &~3 은 페이지를 안 바꾼다. */
        je_u8(e, 0x41); je_u8(e, 0x83); je_u8(e, 0xE2); je_u8(e, 0xFC);                           /* and r10d, ~3 */
        je_u8(e, 0x44); je_u8(e, 0x3B); je_u8(e, 0x14); je_u8(e, 0x25);
        je_u32(e, (UINT32)(UINTN)&g_hyb_tpr_gpa);                                                /* cmp r10d, [g_hyb_tpr_gpa] */
        tpr = je_jcc_fwd(e, 0x4);                                                                /* je → 안 센다 */
        je_u8(e, 0x41); je_u8(e, 0xC1); je_u8(e, 0xEA); je_u8(e, 12);                             /* shr r10d, 12 → 페이지 */
        if (put) {   /* §hv-coalesce — 쓰기: coalesced 페이지면 따로 (HV 에선 exit 아님 · 커널 에뮬만) */
            UINT32 notc, done;
            je_u8(e, 0x44); je_u8(e, 0x0F); je_u8(e, 0xA3); je_u8(e, 0x14); je_u8(e, 0x25);
            je_u32(e, (UINT32)(UINTN)&g_hyb_hvc[0]);                                             /* bt [hvc], r10d */
            notc = je_jcc_fwd(e, 0x3);                                                           /* jnc → 트랩 검사로 */
            je_u8(e, 0x48); je_u8(e, 0xFF); je_u8(e, 0x04); je_u8(e, 0x25);
            je_u32(e, (UINT32)(UINTN)&g_hyb_thunk_c);                                            /* inc qword [g_hyb_thunk_c] */
            done = je_jmp_fwd(e);
            je_patch_fwd(e, notc);
            je_u8(e, 0x44); je_u8(e, 0x0F); je_u8(e, 0xA3); je_u8(e, 0x14); je_u8(e, 0x25);
            je_u32(e, (UINT32)(UINTN)&g_hyb_hvt[1][0]);                                          /* bt [hvt_w], r10d */
            skip = je_jcc_fwd(e, 0x3);
            je_u8(e, 0x48); je_u8(e, 0xFF); je_u8(e, 0x04); je_u8(e, 0x25);
            je_u32(e, (UINT32)(UINTN)&g_hyb_thunk_n[1]);
            if (g_hyb_thunk_pg_on) { je_u8(e, 0x42); je_u8(e, 0xFF); je_u8(e, 0x04); je_u8(e, 0x95); je_u32(e, (UINT32)(UINTN)&g_hyb_thunk_pg[0]); }   /* inc dword [pg + r10*4] */
            je_patch_fwd(e, skip);
            je_patch_fwd(e, done);
        } else {
        je_u8(e, 0x44); je_u8(e, 0x0F); je_u8(e, 0xA3); je_u8(e, 0x14); je_u8(e, 0x25);
        je_u32(e, (UINT32)(UINTN)&g_hyb_hvt[put ? 1 : 0][0]);                                    /* bt [hvt], r10d */
        skip = je_jcc_fwd(e, 0x3);                                                               /* jnc → 안 센다 */
        je_u8(e, 0x48); je_u8(e, 0xFF); je_u8(e, 0x04); je_u8(e, 0x25);
        je_u32(e, (UINT32)(UINTN)&g_hyb_thunk_n[put ? 1 : 0]);                                   /* inc qword [g_hyb_thunk_n[rw]] */
        if (g_hyb_thunk_pg_on) { je_u8(e, 0x42); je_u8(e, 0xFF); je_u8(e, 0x04); je_u8(e, 0x95); je_u32(e, (UINT32)(UINTN)&g_hyb_thunk_pg[0]); }   /* inc dword [pg + r10*4] (HYB_THUNK_PAGES) */
        je_patch_fwd(e, skip);
        }
        je_patch_fwd(e, tpr);
}
static void jit_emit_dev_thunk(jit_emit_t *e, unsigned wi, BOOLEAN put, BOOLEAN wr, BOOLEAN dead)
{
    const UINT8 w = (UINT8)(1u << wi);
    je_alu_ri(e, JALU_SUB, 8, JR_RSP, 8u);
    if (!dead) {
        je_store_d(e, JR_R8,  8, JR_BASE, JIT_PSAVE_DISP(0));
        je_store_d(e, JR_R9,  8, JR_BASE, JIT_PSAVE_DISP(1));
        je_store_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));
    }
    if (put) {
        je_load_d(e, JR_RDI, 8, JR_BASE, JIT_PKEEP_DISP(2));        /* &항목 */
        je_mov_imm(e, JR_R11, 0u);
        je_store_d(e, JR_R11, 8, JR_BASE, JIT_PKEEP_DISP(2));       /* 표식 소비 */
        je_load_d(e, JR_R9, 4, JR_BASE, JIT_PKEEP_DISP(0));         /* lin */
        if (jit_sg_fast_ok()) jit_emit_sg_fast_put(e, w, dead);     /* ★§sg-fast — 코드 페이지의 «블록 없는 칸» 쓰기는 C 콜백 없이 */
    } else {
        if (wr) {
            je_store_d(e, JR_RSI, 8, JR_BASE, JIT_PKEEP_DISP(0));   /* KEEP[0] = lin (0 확장 — 꼬리의 lin 은 32 비트 산술) */
            je_store_d(e, JR_RDI, 8, JR_BASE, JIT_PKEEP_DISP(2));   /* KEEP[2] = &항목 (뒤 구멍 → 쓰기 썽크) */
        }
        je_mov_rr_w(e, 4, JR_R9, JR_RSI);
    }
    je_alu_ri(e, JALU_AND, 4, JR_R9, 0xFFFu);
    je_alu_rm(e, JALU_ADD, 4, JR_R9, JR_RDI, (int)offsetof(tlb_ent_t, ipage));   /* R9 = 내부 주소 */
    je_load_d(e, JR_R11, 8, JR_RDI, (int)offsetof(tlb_ent_t, region));
    {   /* ★§vram-direct — 영역이 «메모리 + 버스 값» (페이서 판 LFB) 이면 콜백·집 대피 없이: 버스 값을 빼고 VRAM 에 바로.
         *   콜백(lfb_pace_read/write)이 하던 일 그대로다.  R8·R10 은 스크래치 (대피했거나 죽었다), 플래그는 깨도 된다. */
        UINT32 norm;
        je_u8(e, 0x4D); je_u8(e, 0x8B); je_u8(e, 0x43); je_u8(e, (UINT8)MMIO_REGION_DIRECT_OFF);   /* mov r8, [r11 + direct] */
        je_test_rr(e, 8, JR_R8, JR_R8); norm = je_jcc_fwd(e, 0x4);                                 /* jz → 콜백 길 */
        if (g_pace_on) {
            je_u8(e, 0x45); je_u8(e, 0x0F); je_u8(e, 0xB7); je_u8(e, 0x53);
            je_u8(e, (UINT8)(MMIO_REGION_CYC_OFF + (put ? 6u : 0u) + wi * 2u));                    /* movzx r10d, word [r11 + cyc[rw][wi]] */
            je_u8(e, 0x4C); je_u8(e, 0x29); je_u8(e, 0x95); je_u32(e, (UINT32)offsetof(jit_cpu_t, cyc_left));   /* sub [rbp+left], r10 */
            je_u8(e, 0x4C); je_u8(e, 0x01); je_u8(e, 0x14); je_u8(e, 0x25); je_u32(e, (UINT32)(UINTN)&g_pace_cat[0]);   /* add [abs32 cat0], r10 */
        }
        je_u8(e, 0x45); je_u8(e, 0x8B); je_u8(e, 0x53); je_u8(e, (UINT8)MMIO_REGION_DMASK_OFF);    /* mov r10d, [r11 + mask] */
        je_u8(e, 0x45); je_u8(e, 0x21); je_u8(e, 0xCA);                                             /* and r10d, r9d */
        if (put) {
            if (w == 2u) je_u8(e, 0x66);
            je_u8(e, 0x43); je_u8(e, w == 1u ? 0x88 : 0x89); je_u8(e, 0x34); je_u8(e, 0x10);        /* mov [r8 + r10], sil/si/esi */
            je_alu_rr(e, JALU_XOR, 4, JR_RDI, JR_RDI);                                              /* 쓰기 썽크의 나가는 규약 */
        } else if (w == 1u) { je_u8(e, 0x43); je_u8(e, 0x0F); je_u8(e, 0xB6); je_u8(e, 0x34); je_u8(e, 0x10); }   /* movzx esi, byte [r8+r10] */
        else if (w == 2u)   { je_u8(e, 0x43); je_u8(e, 0x0F); je_u8(e, 0xB7); je_u8(e, 0x34); je_u8(e, 0x10); }   /* movzx esi, word [r8+r10] */
        else                { je_u8(e, 0x43); je_u8(e, 0x8B); je_u8(e, 0x34); je_u8(e, 0x10); }                   /* mov esi, [r8+r10] */
        /* ★§hyb-direct-count (12-10 · 대조 벤치 Y4) — 직행 갈래도 센다: «HV 에서 그 영역은 RAM» 이 늘 참은 아니다 — Cirrus 는 A0000 을
         *   제 덫 엔진으로 HV 에서도 트랩 (coalesced 링) 한다.  안 세면 JIT 의 블릿 창이 «장치 접근 0» 으로 보여 JIT → HV 를 고르고, HV 가
         *   블릿을 창 하나 동안 링으로 치른 뒤 돌아왔다 (PC Player 프레임마다 왕복).  비트맵이 판정하므로 HV 가 RAM 으로 사상하는 페이지는
         *   그대로 안 센다. */
        if (g_hyb_thunk_count && hyb_thunk_countable()) jit_emit_hyb_count(e, put);
        if (!dead) {
            je_load_d(e, JR_R8,  8, JR_BASE, JIT_PSAVE_DISP(0));
            je_load_d(e, JR_R9,  8, JR_BASE, JIT_PSAVE_DISP(1));
            je_load_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));
        }
        je_alu_ri(e, JALU_ADD, 8, JR_RSP, 8u);
        je_u8(e, 0xC3);
        je_patch_fwd(e, norm);
    }
    /* ★§hyb-hvt — 콜백 갈래 = 장치.  계측 판만 굽는다 (일반 판의 썽크는 바이트가 그대로다): gpa = iaddr − delta 의 페이지가 HV 트랩
     *   비트맵에 서 있으면 (HV 였다면 exit) 계수기 하나 — C 호출 없이 다섯 명령.  R10 · 플래그는 이 자리에서 깨도 된다 (위 직행 갈래와 같다).
     *   §vram-direct 갈래 (위) 는 안 센다 — HV 에서 그 영역은 RAM 매핑이다. */
    if (g_hyb_thunk_count && hyb_thunk_countable()) jit_emit_hyb_count(e, put);

    je_store_d(e, JR_RAX, 8, JR_BASE, JIT_PSAVE_DISP(3));           /* 집 대피 (C 호출) */
    je_store_d(e, JR_RCX, 8, JR_BASE, JIT_PSAVE_DISP(4));
    je_store_d(e, JR_RDX, 8, JR_BASE, JIT_PSAVE_DISP(5));
    if (g_pace_on) {
        /* ★§pacer — 장치 접근 한 번의 버스 시간 (영역의 사이클 표 — mmio_set_ctx_bus_ns).  RAX 는 방금 대피했고 플래그는 깨도 된다. */
        je_u8(e, 0x41); je_u8(e, 0x0F); je_u8(e, 0xB7); je_u8(e, 0x43);
        je_u8(e, (UINT8)(MMIO_REGION_CYC_OFF + (put ? 6u : 0u) + wi * 2u));        /* movzx eax, word [r11 + cyc[rw][wi]] */
        je_u8(e, 0x48); je_u8(e, 0x29); je_u8(e, 0x85); je_u32(e, (UINT32)offsetof(jit_cpu_t, cyc_left));   /* sub [rbp+left], rax */
        je_u8(e, 0x48); je_u8(e, 0x01); je_u8(e, 0x04); je_u8(e, 0x25); je_u32(e, (UINT32)(UINTN)&g_pace_cat[0]);   /* add [abs32 cat0], rax (보고) */
    }
    if (put) { je_mov_rr_w(e, 4, JR_RDX, JR_RSI); je_mov_imm(e, JR_RCX, w); }   /* write(ctx, iaddr, val, size) */
    else       je_mov_imm(e, JR_RDX, w);                                          /* read(ctx, iaddr, size) */
    je_mov_rr_w(e, 4, JR_RSI, JR_R9);
    je_load_d(e, JR_RDI, 8, JR_R11, (int)MMIO_REGION_CTX_OFF);
    je_xmm_guard(e);                                                /* §xmm-res — 장치 콜백 (C) 앞 */
    je_call_mem_d(e, JR_R11, put ? (int)MMIO_REGION_WRITE_OFF : (int)MMIO_REGION_READ_OFF);
    if (!put) je_mov_rr_w(e, 4, JR_RSI, JR_RAX);                    /* 값 (UINT32 — 상위 32 는 SysV 가 안 정한다) */
    je_load_d(e, JR_RAX, 8, JR_BASE, JIT_PSAVE_DISP(3));
    je_load_d(e, JR_RCX, 8, JR_BASE, JIT_PSAVE_DISP(4));
    je_load_d(e, JR_RDX, 8, JR_BASE, JIT_PSAVE_DISP(5));
    if (put) je_alu_rr(e, JALU_XOR, 4, JR_RDI, JR_RDI);
    if (!dead) {
        je_load_d(e, JR_R8,  8, JR_BASE, JIT_PSAVE_DISP(0));
        je_load_d(e, JR_R9,  8, JR_BASE, JIT_PSAVE_DISP(1));
        je_load_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));
    }
    je_alu_ri(e, JALU_ADD, 8, JR_RSP, 8u);
    je_u8(e, 0xC3);
}
static UINT8 *jit_proc_addr_mem_dev(unsigned wi, unsigned seg, unsigned wr, unsigned pe)
{ return g_dsl_proc_mem_dev_addr[DSL_PROC_MEM_DEV_IDX(wi, seg, wr, pe)]; }
/* 셸 — 들어올 때 RSI = lin · EDI = k · R11 = proc · RSP ≡ 8 (mod 16) · 집 산 채 · R8~R10 var.
 * proc 은 `call r11` 로 RSP ≡ 0 에서 들어가 잎을 SysV 정렬로 부를 수 있다. */
/* ★§novar — var(R8~R10)의 대피는 셸이 한다 (proc 안에서 R8~R10 은 스크래치 · proc 은 빌린 집만 지킨다).  그 자리 뒤에 var 가 안 읽히면
 *   (`JIT_MEMF_NOVAR`, 컴파일러가 판정) 대피 없는 셸을 고른다.  복구는 호출 «바로 뒤» — join 의 ret 도 bail 도 그 뒤다. */
/* ★검증판(poison): novar 셸이 proc 뒤에 R8~R10 을 독값으로 덮는다 — «그 자리 뒤에 var 가 안 읽힌다» 는 컴파일러의
 *   판정이 틀리면 결과가 갈려 캠페인이 문다 (proc 이 우연히 R8 을 안 건드려 틀린 판정이 숨는 일이 없게). */
static void jit_emit_proc_shell_body(jit_emit_t *e, BOOLEAN flags_live, BOOLEAN novar, BOOLEAN poison)
{
    UINT32 fail;
    je_store_d(e, JR_RDI, 4, JR_BASE, JIT_PK_DISP);              /* k → 칸 (bail 의 이탈값) */
    if (!novar) {
        je_store_d(e, JR_R8,  8, JR_BASE, JIT_PSAVE_DISP(0));
        je_store_d(e, JR_R9,  8, JR_BASE, JIT_PSAVE_DISP(1));
        je_store_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));
    }
    je_call_reg(e, JR_R11);                                      /* proc: RSI = 값 · EDI = 상태 (0 정상 · 1 join · ≥2 실패) */
    if (!novar) {
        je_load_d(e, JR_R8,  8, JR_BASE, JIT_PSAVE_DISP(0));
        je_load_d(e, JR_R9,  8, JR_BASE, JIT_PSAVE_DISP(1));
        je_load_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));
    } else if (poison) {
        je_movabs(e, JR_R8,  0xDEAD00080BADF00Dull);
        je_movabs(e, JR_R9,  0xDEAD00090BADF00Dull);
        je_movabs(e, JR_R10, 0xDEAD000A0BADF00Dull);
    }
    je_alu_ri(e, JALU_CMP, 4, JR_RDI, 1u);
    fail = je_jcc_fwd(e, 0x7);                                   /* ja fail (≥ 2) */
    je_u8(e, 0x75); je_u8(e, 0x01);                              /* jne +1 (상태 0 → 스크래치 길) */
    je_u8(e, 0xC3);                                              /* 상태 1 = join: RSI = 호스트 포인터 · RDI = 1 ≠ 0 — 그대로 ret (§res-dup: 중간 구멍이 본문 A 로 되돌린다) */
    je_movabs(e, JR_RDI, (UINT64)(UINTN)&g_jit_memscratch);
    je_store_d(e, JR_RSI, 8, JR_RDI, 0);                         /* [scratch] = 값 */
    je_mov_rr64(e, JR_RSI, JR_RDI);                              /* RSI = &scratch (본문은 여기서 읽는다) */
    je_alu_rr(e, JALU_XOR, 4, JR_RDI, JR_RDI);                   /* RDI = 0 — «느린 길» 표식 */
    je_u8(e, 0xC3);
    je_patch_fwd(e, fail);
    /* bail — 옛 스텁의 `jit_emit_stub_bail` 과 같은 되감기, 다만 pad 가 없고 집이 살아 있다 (flush 는 호출자가). */
    if (flags_live) {
        je_add_rsp(e, 8u + 8u);                                  /* 반환 주소 · 브래킷 pad → [rsp] = 저장된 rflags */
        je_u8(e, 0x9D);                                          /* popfq */
        je_flags_merge(e, JIT_RFLAGS_DISP);                      /* c->rflags ← host EFLAGS (RSI/RDI 스크래치) */
    } else {
        je_add_rsp(e, 8u + 16u);                                 /* 반환 주소 · 브래킷 */
    }
    je_load_d(e, JR_RSI, 4, JR_BASE, JIT_PK_DISP);               /* esi = k */
    je_exit_cyc_dyn(e);
    je_exit_to_c(e, TRUE);                                       /* 집 산 채 → ret */
}
/* ══ §rd-stub — B 판 닫힌 읽기의 느린 착지 (2026-09-30) ═════════════════════════════════════════════════════════════
 * 들어올 때: RSI = lin · RDI = &항목 (장치 우선 판만 쓴다 — 꼬리의 태그 출구가 세웠다) · R11d = k | proc 색인<<16 ·
 *   스택 [ret][rflags] — 자리의 `pushfq ; call` 이 옛 괄호(`pushfq ; sub rsp,8`)와 같은 16 B 모양을 만든다 (pad = 반환 주소).
 *   그래서 셸의 bail 되감기(`add rsp, 8+16` · 플래그 산 판은 `add rsp,16 ; popfq`)가 그대로 옳다 — 반환 주소째 버리고 나간다.
 * 나갈 때: RSI = &scratch(값) 또는 join 의 호스트 포인터 — 옛 착지와 같다.  자리가 `popfq` 로 게스트 플래그를 되돌린다.
 * 장치 우선 판: 태그 `P | DEV` · 감시 세대가 맞으면 직행 썽크(§dev-direct), 아니면 일반 판으로 떨어진다. */
static UINT8 *g_rd_proc_tab[64];                 /* 색인 = wi*12 + seg*2 + pe → mem_get<w, seg, R, pe> */
static void jit_emit_rd_stub(jit_emit_t *e, BOOLEAN dev, UINT8 w, BOOLEAN cpl3, unsigned ix)
{
    if (dev) {
        UINT8 sv = g_xlate_mode;
        jea_t Jd; __builtin_memset(&Jd, 0, sizeof Jd); Jd.w = w; Jd.seg = VM_SEG_DS;
        je_store_d(e, JR_R11, 4, JR_BASE, JIT_PK_DISP);          /* 짐 대피 (셸이 곧 k 로 덮는다) — 판정이 R11 을 쓴다 */
        g_xlate_mode = (UINT8)(cpl3 ? JIT_MODE_CPL3 : 0u);
        UINT32 gen = jpr_dev_tag_check(e, w, FALSE);
        g_xlate_mode = sv;
        jpr_dev_direct_get(e, &Jd, FALSE, (UINT8)((ix & 2u) ? JIT_MEMF_NOVAR : 0u));
        je_u8(e, 0xC3);
        je_patch_fwd(e, gen);
        je_load_d(e, JR_R11, 4, JR_BASE, JIT_PK_DISP);
    }
    je_mov_rr_w(e, 4, JR_RDI, JR_R11);
    je_alu_ri(e, JALU_AND, 4, JR_RDI, 0xFFFFu);                   /* EDI = k */
    je_u8(e, 0x41); je_u8(e, 0xC1); je_u8(e, 0xEB); je_u8(e, 0x10);   /* shr r11d, 16 */
    je_u8(e, 0x56);                                              /* push rsi */
    je_movabs(e, JR_RSI, (UINT64)(UINTN)&g_rd_proc_tab[0]);
    je_u8(e, 0x4E); je_u8(e, 0x8B); je_u8(e, 0x1C); je_u8(e, 0xDE);   /* mov r11, [rsi + r11*8] */
    je_u8(e, 0x5E);                                              /* pop rsi */
    je_call_mem_d(e, JR_BASE, JIT_PROCSHELL_DISP(ix));
    je_u8(e, 0xC3);
}
/* ══ §w-stub — B 판 쓰기의 식은 갈래 (2026-09-30) ═══════════════════════════════════════════════════════════════
 * 들어올 때(일반·장치 RMW·뒤): RSI = lin (뒤는 값 없음) · RDI = &항목 (장치 판만) · R11d = k | proc 색인<<16 · 스택 [ret][rflags]
 *   (자리의 `pushfq ; call` — 옛 괄호와 같은 16 B 모양이라 셸의 bail 되감기가 그대로다).
 * 장치 순수 저장(NF): 들어올 때 스택 [ret][게스트 rcx] · 플래그 괄호 없음 — 판정이 플래그 무관(`jrcxz`)이라.  장치면 KEEP[0] = lin ·
 *   KEEP[2] = &항목 · RSI = &scratch 로 `ret` (자리가 `pop rcx` 한다), 아니면 반환 주소 +3 (바로 뒤 일반 자리로). */
static UINT8 *g_wf_proc_tab[128], *g_wb_proc_tab[128];   /* 색인 = wi*24 + seg*4 + (rmw|defer)*2 + pe */
static void jit_emit_wnf_stub(jit_emit_t *e, UINT8 w, BOOLEAN cpl3)
{
    UINT32 mt, mg; UINT8 sv = g_xlate_mode;
    g_xlate_mode = (UINT8)(cpl3 ? JIT_MODE_CPL3 : 0u);
    jpr_dev_tag_check_nf(e, w, TRUE, &mt, &mg);
    g_xlate_mode = sv;
    je_store_d(e, JR_RSI, 8, JR_BASE, JIT_PKEEP_DISP(0));       /* KEEP<4>[0] = lin */
    je_store_d(e, JR_RDI, 8, JR_BASE, JIT_PKEEP_DISP(2));       /* KEEP<8>[2] = &항목 (뒤 스텁 → 쓰기 썽크) */
    je_movabs(e, JR_RSI, (UINT64)(UINTN)&g_jit_memscratch);     /* 본문 B 의 자리 */
    je_u8(e, 0xC3);
    je_patch_fwd(e, mt); je_patch_fwd(e, mg);
    je_u8(e, 0x41); je_u8(e, 0x5B);                              /* pop r11 (반환 주소) */
    je_lea_d64(e, JR_R11, JR_R11, 3);                            /* +3 — `pop rcx ; jmp short` 를 건너 일반 자리로 (플래그 불변) */
    je_u8(e, 0x41); je_u8(e, 0x53);                              /* push r11 */
    je_u8(e, 0xC3);
}
static void jit_emit_wf_stub(jit_emit_t *e, BOOLEAN dev, UINT8 w, BOOLEAN cpl3, unsigned ix)
{
    if (dev) {                                                   /* 장치 RMW — 값을 읽어 스크래치 · KEEP[0]·[2] */
        UINT8 sv = g_xlate_mode;
        jea_t Jd; __builtin_memset(&Jd, 0, sizeof Jd); Jd.w = w; Jd.seg = VM_SEG_DS;
        je_store_d(e, JR_R11, 4, JR_BASE, JIT_PK_DISP);
        g_xlate_mode = (UINT8)(cpl3 ? JIT_MODE_CPL3 : 0u);
        UINT32 gen = jpr_dev_tag_check(e, w, TRUE);
        g_xlate_mode = sv;
        jpr_dev_direct_get(e, &Jd, TRUE, (UINT8)((ix & 2u) ? JIT_MEMF_NOVAR : 0u));
        je_u8(e, 0xC3);
        je_patch_fwd(e, gen);
        je_load_d(e, JR_R11, 4, JR_BASE, JIT_PK_DISP);
    }
    je_mov_rr_w(e, 4, JR_RDI, JR_R11);
    je_alu_ri(e, JALU_AND, 4, JR_RDI, 0xFFFFu);                   /* EDI = k */
    je_u8(e, 0x41); je_u8(e, 0xC1); je_u8(e, 0xEB); je_u8(e, 0x10);   /* shr r11d, 16 */
    je_u8(e, 0x56);                                              /* push rsi */
    je_movabs(e, JR_RSI, (UINT64)(UINTN)&g_wf_proc_tab[0]);
    je_u8(e, 0x4E); je_u8(e, 0x8B); je_u8(e, 0x1C); je_u8(e, 0xDE);   /* mov r11, [rsi + r11*8] */
    je_u8(e, 0x5E);                                              /* pop rsi */
    je_call_mem_d(e, JR_BASE, JIT_PROCSHELL_DISP(ix));
    je_test_rr(e, 4, JR_RDI, JR_RDI);
    {   UINT32 nj = je_jcc_fwd(e, 0x4);                          /* jz → 일반 (본문 B) */
        je_u8(e, 0x48); je_u8(e, 0x83); je_u8(e, 0x04); je_u8(e, 0x24); je_u8(e, 0x02);   /* add qword [rsp], 2 — join → 본문 A */
        je_patch_fwd(e, nj); }
    je_u8(e, 0xC3);
}
static void jit_emit_wb_stub(jit_emit_t *e, UINT8 w, unsigned ix, BOOLEAN direct)
{
    je_movabs(e, JR_RSI, (UINT64)(UINTN)&g_jit_memscratch);
    if (w == 8u)      je_load_d(e, JR_RSI, 8, JR_RSI, 0);        /* rsi = [scratch] 64 (cmpxchg8b m64) */
    else if (w == 4u) je_mov_rm0(e, 4, JR_RSI);                  /* esi = [scratch] (본문 B 가 썼다) */
    else              je_movx_rm0(e, JR_RSI, w, 4, FALSE);
    if (direct) {                                                /* §dev-direct — 착지가 KEEP[2] 를 세웠으면 쓰기 썽크 */
        je_store_d(e, JR_R11, 4, JR_BASE, JIT_PK_DISP);
        je_load_d(e, JR_R11, 8, JR_BASE, JIT_PKEEP_DISP(2));
        je_test_rr(e, 8, JR_R11, JR_R11);
        UINT32 gen = je_jcc_fwd(e, 0x4);
        je_movabs(e, JR_R11, (UINT64)(UINTN)jit_dev_thunk_put(jit_proc_wi(w), (ix & 2u) ? 1u : 0u));
        je_call_reg(e, JR_R11);
        /* §smc-guard — 자기 수정은 소프트 폴트다: 직행 쓰기가 도는 블록 자신을 덮었으면 (코드 페이지 콜백이 `g_selfmod_hit`)
         *   쓰기는 이미 끝났으니 여기서 곧장 떠난다 — 반환 주소를 버리고 자리의 게스트 플래그를 `popfq` → 파일로 병합 →
         *   `esi = k` (C 가 표식을 보고 rip 을 k+1 로).  지연판(짐의 defer 비트)은 그냥
         *   돌아간다 — 뒤따르는 bail·블록 꼬리가 표식을 본다.  스텁 안이라 자리 바이트는 0 이고, 괄호 안이라 플래그는 죽어 있다. */
        je_movabs(e, JR_R11, (UINT64)(UINTN)&g_selfmod_hit);
        je_u8(e, 0x41); je_u8(e, 0x80); je_u8(e, 0x3B); je_u8(e, 0x00);   /* cmp byte [r11], 0 */
        {   UINT32 sm = je_jcc_fwd(e, 0x5);                      /* jne → 소프트 폴트 */
            je_u8(e, 0xC3);
            je_patch_fwd(e, sm); }
        je_load_d(e, JR_RSI, 4, JR_BASE, JIT_PK_DISP);           /* esi = 짐 */
        je_u8(e, 0xF7); je_u8(e, 0xC6); je_u32(e, 1u << 17);     /* test esi, defer 비트 */
        {   UINT32 nd = je_jcc_fwd(e, 0x4);                      /* jz → 지연 아님 */
            je_u8(e, 0xC3);                                      /* 지연판: 돌아간다 */
            je_patch_fwd(e, nd); }
        je_alu_ri(e, JALU_AND, 4, JR_RSI, 0xFFFFu);              /* esi = k */
        /* 되감기 — 셸의 bail 과 같은 규칙 (`jit_emit_proc_shell_body`): 플래그가 산 자리면 괄호의 rflags 를 `popfq` 해 파일로
         *   병합, 죽은 자리면 파일이 정본이니 버리기만 한다 (죽은 자리의 rflags 는 게스트 것이 아니다 — 병합하면 덮어쓴다). */
        if (ix & 1u) {
            je_u8(e, 0x48); je_u8(e, 0x8D); je_u8(e, 0x64); je_u8(e, 0x24); je_u8(e, 0x08);   /* lea rsp, [rsp+8] — 반환 주소 */
            je_u8(e, 0x9D);                                      /* popfq — 자리가 넣은 게스트 플래그 */
            je_u8(e, 0x56);                                      /* push rsi (k) — 병합이 RSI/RDI 를 스크래치로 쓴다 */
            je_flags_merge(e, JIT_RFLAGS_DISP);
            je_u8(e, 0x5E);                                      /* pop rsi (k) */
        } else {
            je_u8(e, 0x48); je_u8(e, 0x8D); je_u8(e, 0x64); je_u8(e, 0x24); je_u8(e, 0x10);   /* lea rsp, [rsp+16] — 반환 주소 · 괄호 */
        }
        je_exit_cyc_dyn(e);
        je_exit_to_c(e, TRUE);
        je_patch_fwd(e, gen);
        je_load_d(e, JR_R11, 4, JR_BASE, JIT_PK_DISP);
    }
    je_mov_rr_w(e, 4, JR_RDI, JR_R11);
    je_alu_ri(e, JALU_AND, 4, JR_RDI, 0xFFFFu);                   /* EDI = k */
    je_u8(e, 0x41); je_u8(e, 0xC1); je_u8(e, 0xEB); je_u8(e, 0x10);   /* shr r11d, 16 */
    je_u8(e, 0x56);                                              /* push rsi (값) */
    je_movabs(e, JR_RSI, (UINT64)(UINTN)&g_wb_proc_tab[0]);
    je_u8(e, 0x4E); je_u8(e, 0x8B); je_u8(e, 0x1C); je_u8(e, 0xDE);   /* mov r11, [rsi + r11*8] */
    je_u8(e, 0x5E);                                              /* pop rsi */
    je_call_mem_d(e, JR_BASE, JIT_PROCSHELL_DISP(ix));
    je_u8(e, 0xC3);
}
/* ══ §win-site — 패치된 창 자리마다 «그 자리 전용» 판정 코드 (2026-10-04, 사용자 설계) ═════════════════════════════════
 * 창이 «영구» 로 못 받는 자리(장치 · 코드 페이지 쓰기 · …)를 고칠 때, 공용 물러서기 스텁(§win-fallback)으로 `call` 하는 대신 그 자리
 *   전용 판정을 아레나에 짓고 자리 nop8 머리를 `jmp rel32` 로 바꾼다.  공용 스텁은 자리마다 다른 «돌아갈 곳» 을 반환 주소로만 알아서 `call`
 *   이어야 했고, 장치·실패 갈래는 반환 칸을 착지로 바꿔 `ret` 했다 — 그 ret 이 매번 빗나갔다 (Trio64 uvga 쓰기 +14.6 ns, 10-04 실측).
 *   전용 판정은 본문·착지 주소를 즉치로 가지므로 갈래마다 `jmp` 하나다.
 * ★같은 자리가 한 번은 장치, 한 번은 RAM 일 수 있다 — 그래서 판정은 TLB 꼬리와 같다 (세그 게이트 · 걸침 · 항목 태그):
 *     태그 = 이 페이지        → RSI = 호스트 포인터 · `pop rcx` · jmp 본문 (gs 접두 «다음» 바이트 — 접두 없는 본문)
 *     태그 = 이 페이지 | DEV  → 감시 세대만 보고, 착지가 부르던 장치 스텁(순수 저장 wnf · 읽기 rd · RMW wf)의 일을 여기서 하고 그
 *                               call «다음»(착지의 검사 뒤)으로 — 착지 스텁의 태그·세대 재검사를 안 한다.  착지 안의 그 call 을
 *                               방출 모양 그대로 찾는다 (못 찾으면 착지로 — 중복이 남을 뿐 옳다).
 *     그 밖                    → 착지 (들어갈 때 상태 = 공용 스텁과 같다: [rsp] = 게스트 RCX · RSI = lin | 게이트 · RDI = &항목).
 *   걸침은 공용 스텁처럼 보수(lin + 15) — 폭을 모르는 자리라서.  걸치면 착지가 정확히 본다.
 * ★수명 = 블록 (a): 블록의 `wsite` 목록에 매달아 블록 코드와 함께 bin 으로 돌아간다.  할당은 VM 안 #PF 처리기에서 일어나므로
 *   bin · 지금 조각 꼬리에서만 받는다 (늘리기 = mmap · 하드 리셋 = 도는 블록을 지운다) — 못 받으면 공용 스텁으로. */
UINT64 g_winvm_site_own, g_winvm_site_dk[4], g_winvm_site_fail;
UINT32 g_winvm_site_maxlen;
/* ══ §wsite-decay — 자리 패치는 «패치를 일으킨 조건» 이 이어지는 동안만 산다 (2026-10-12, 사용자 설계) ═══════════════════════
 * 자리를 고치는 조건은 WF_OURS(장치 · 코드 페이지 쓰기 · …)뿐이고 게스트 의미 폴트(WF_GUEST)·채움(WF_FILL)은 처리기 몫이다.  그런데
 *   패치는 블록이 사는 동안 영구라, 부팅 중 장치·SMC 로 고쳐진 자리가 그 이유가 사라진 뒤에도 판정 코드를 지난다: Win95 부팅 판
 *   유휴에서 DEV 갈래를 60 s 동안 한 번도 안 지난 패치 자리 338 개가 초당 290 만 번 돌았고(스냅샷 판에는 그런 자리가 없다), 그것만
 *   되돌리자 0.50 → 0.55 (스냅샷 판 0.57) — bench-results/20261012-wsite-decay.
 * ∴ 판정 코드의 DEV 갈래(태그 = P | DEV — 장치 프레임 · 코드 페이지 쓰기)가 자리의 표식 바이트에 1 을 적고, 세대마다 표의
 *   1/`WSD_EPOCHS` 를 훑어 0 이면 그 자리를 제자리에서 되돌린다(nop8 머리 · gs) — `WSD_EPOCHS` 세대(2 s, §smc-blkcap 과 같은 창) 동안
 *   조건을 안 밟은 자리다.  조건이 다시 오면 창 폴트가 WF_OURS 로 다시 고친다 — 스냅샷 판과 같은 상태로 수렴한다.
 *   태그가 아예 안 서는 WF_OURS(큰 페이지 · 빠른 비트 없는 프레임)는 DEV 갈래를 못 지나 창마다 되돌림 → 폴트 한 번 → 재패치를 돈다
 *   (자리당 2 s 에 한 번).
 * ★훑기는 사슬 입구(`jit_run_block`)에서 한다 — 세대 타이머 콜백은 블록 «안» 에서도 불린다(HLT 도우미가 타이머 큐를 비운다 —
 *   `jit_helper_hlt`): 거기서 판정 코드를 놓으면 아직 그 위에 있는 프레임으로 돌아온다.
 *   표식은 데이터 배열이다 (코드 아레나 안에 두면 쓰기가 코드 줄을 건드린다).  자리 기록 영역 끝 4 바이트 = 색인. */
#define WSD_N      65536u
#define WSD_NONE   0xFFFFFFFFu
#define WSD_EPOCHS 20u
static UINT8        g_wsd_hit[WSD_N];
static UINT8       *g_wsd_rec[WSD_N];
static jit_block_t *g_wsd_blk[WSD_N];
static UINT32       g_wsd_free[WSD_N], g_wsd_nfree, g_wsd_hi, g_wsd_pos, g_wsd_ep;
UINT64              g_wsd_undone, g_wsd_full;
static void wsd_reset(void) { memset(g_wsd_rec, 0, sizeof g_wsd_rec); g_wsd_nfree = g_wsd_hi = g_wsd_pos = 0u; }
static UINT32 wsd_ix(const UINT8 *r) { UINT32 ix; memcpy(&ix, r + g_jit_class_bytes[r[8]] - 4u, 4u); return ix; }
static void wsd_release(const UINT8 *r)
{
    const UINT32 ix = wsd_ix(r);
    if (ix < g_wsd_hi && g_wsd_rec[ix] == r) { g_wsd_rec[ix] = (UINT8 *)0; g_wsd_free[g_wsd_nfree++] = ix; }
}
static UINT8 *jit_code_alloc_nogrow(UINT32 need, UINT8 *out_cls)
{
    int c = jit_size_class(need);
    if (g_jit_freebin[c]) {
        UINT8 *r = (UINT8 *)g_jit_freebin[c];
        g_jit_freebin[c] = *(void **)r;
        g_jit_code_reuse++;
        *out_cls = (UINT8)c; return r;
    }
    UINT32 csz = g_jit_class_bytes[c];
    if (!g_jit_chunk_cur || g_jit_chunk_cur->tail + csz > g_jit_chunk_cur->size) return (UINT8 *)0;
    UINT8 *r = g_jit_chunk_cur->base + g_jit_chunk_cur->tail;
    g_jit_chunk_cur->tail += csz;
    *out_cls = (UINT8)c; return r;
}
/* 블록 코드를 bin 에 돌려줄 때 같이 — 영역 머리 [0..7] = 다음 · [8] = 크기 클래스 (코드는 +16). */
static void jit_wsite_free(jit_block_t *b)
{
    UINT8 *r = b->wsite;
    while (r) { UINT8 *n = *(UINT8 **)(void *)r; wsd_release(r); jit_code_free(r, r[8]); r = n; }
    b->wsite = (UINT8 *)0;
}
/* §wsite-decay — 자리 하나를 제자리에서 되돌린다: nop8 머리 (기록 [9..13]) · 본문 머리 ds → gs.  블록의 목록에 없으면(블록이 죽어 다시
 *   쓰였다) 색인만 놓는다. */
static void wsd_undo(UINT32 ix)
{
    UINT8 *const r = g_wsd_rec[ix];
    jit_block_t *const b = g_wsd_blk[ix];
    UINT8 **pp = &b->wsite;
    while (*pp && *pp != r) pp = (UINT8 **)(void *)*pp;
    if (!*pp) { g_wsd_rec[ix] = (UINT8 *)0; g_wsd_free[g_wsd_nfree++] = ix; return; }
    UINT16 toff; memcpy(&toff, r + 14, 2u);
    UINT8 *const t = (UINT8 *)(void *)b->fn + toff;
    UINT8 *const body = t + ((t[8] != 0x59u) ? WIN_VM_TAIL - 1u : WIN_VM_TAIL);
    if ((UINT32)toff + WIN_VM_TAIL >= b->code_len || t[0] != 0xE9u || body[0] != 0x3Eu) {   /* 패치 모양이 아니다 — 손대지 않고 색인만 놓는다 */
        g_wsd_rec[ix] = (UINT8 *)0; g_wsd_free[g_wsd_nfree++] = ix; return; }
    memcpy(t, r + 9, 5u); body[0] = JIT_WSEG;
    *pp = *(UINT8 **)(void *)r;
    wsd_release(r); jit_code_free(r, r[8]);
    g_wsd_undone++;
}
static void wsd_sweep(void)
{
    if (g_wsd_ep == g_cpw_epoch) return;
    g_wsd_ep = g_cpw_epoch;
    const UINT32 end = g_wsd_pos + (g_wsd_hi + WSD_EPOCHS - 1u) / WSD_EPOCHS;
    for (UINT32 ix = g_wsd_pos; ix < end && ix < g_wsd_hi; ix++) {
        if (!g_wsd_rec[ix]) continue;
        if (g_wsd_hit[ix]) { g_wsd_hit[ix] = 0u; continue; }
        wsd_undo(ix);
    }
    g_wsd_pos = (end >= g_wsd_hi) ? 0u : end;
}
static void je_jmp_abs32(jit_emit_t *e, const UINT8 *to)
{
    const INT64 rel = (INT64)(UINTN)to - (INT64)(UINTN)(e->buf + e->len + 5u);
    if (rel != (INT64)(INT32)rel) { e->overflow = 1; return; }
    je_u8(e, 0xE9); je_u32(e, (UINT32)(INT32)rel);
}
/* ★§win-frag — 폴트 자리(RIP) → 창 꼬리.  폴트는 앞 구멍 «바로 뒤» 명령(재료 · 손 레시피 본문의 첫 명령 — gs 머리)에서만 난다:
 *   그 바로 앞이 꼬리(자리 nop8 — 착지는 그 끝 3 바이트 · [pop rcx])다.  모양이 아니면 NULL. */
void jit_strict_die_ext(const char *what, const char *detail);   /* mmu.c (창 폴트 처리기) 가 부른다 */
void jit_strict_die_ext(const char *what, const char *detail) { jit_strict_die(what, detail); }
UINT8 *jit_win_site_tail(UINT8 *rip, BOOLEAN *np_out)
{
    UINT8 *h = rip;
    const BOOLEAN np = h[-1] != 0x59;
    UINT8 *t = h - (np ? WIN_VM_TAIL - 1u : WIN_VM_TAIL);
    if (rip[0] != JIT_WSEG || t[0] != 0x0F || t[1] != 0x1F || t[2] != 0x84) return (UINT8 *)0;   /* nop8 — SIB·disp 첫 바이트 = 자리 사실 · 나머지 = 착지 */
    *np_out = np;
    return t;
}
BOOLEAN jit_win_site_patch(UINT8 *rip, unsigned v)
{
    BOOLEAN np = FALSE;
    UINT8 *const t = jit_win_site_tail(rip, &np);
    if (!t) return FALSE;
    jit_block_t *b = (jit_block_t *)jit_cur_block();
    if (!b || !b->code_len || t < (UINT8 *)(void *)b->fn || rip >= (UINT8 *)(void *)b->fn + b->code_len) return FALSE;
    UINT8 *const land = jit_win_land(t), *const body = rip;  /* §win-frag — 폴트 자리부터 다시 · 착지 = 자리 nop8 (§win-land) */
    const BOOLEAN wr = (v & 2u) != 0u, cpl3 = (v & 1u) != 0u;
    const int toff = (int)(wr ? (cpl3 ? offsetof(tlb_ent_t, tag_wu) : offsetof(tlb_ent_t, tag_ws))
                              : (cpl3 ? offsetof(tlb_ent_t, tag_ru) : offsetof(tlb_ent_t, tag_rs)));
    /* 착지의 장치 갈래 찾기 — 착지(앞에 z0m 서두가 붙을 수 있다) 안의 «장치 스텁 call» 을 찾아 그 스텁이 하던 일을 여기서 하고
     *   call «다음»(검사 뒤)으로 간다.  ★우리가 방출한 모양만 받는다 (정확한 바이트 · 표 변위) — 아니면 착지로 (중복이 남을 뿐 옳다).
     *     dk 1  wnf (장치 순수 저장) : `call [rbp+WF_NF]` 뒤가 `pop rcx ; jmp short B`         → KEEP · scratch
     *     dk 2  rd 장치              : `pop rcx ; pushfq ; mov r11d,짐 ; call [rbp+RDSTUB 장치]` → 직행 읽기 썽크 (값 → scratch)
     *     dk 3  wf 장치 (RMW)        : `pop rcx ; pushfq ; mov r11d,짐 ; call [rbp+WF_DEV]`     → 직행 읽기 썽크 (RMW: KEEP 도) */
    unsigned dk = 0u, dwi = 0u, ddead = 0u;
    UINT8 *cont = (UINT8 *)0;
    {   const unsigned c3 = cpl3 ? 1u : 0u;
        for (unsigned i = 0; i + 8u <= 80u && !dk; i++) {
            if (land[i] != 0xFF || land[i + 1] != 0x95) continue;
            INT32 d; memcpy(&d, land + i + 2, 4);
            if (wr) for (unsigned wi = 0; wi < 3u && !dk; wi++)
                if (d == JIT_WFSTUB_DISP(WF_NF(wi, c3)) && land[i + 6] == 0x59 && land[i + 7] == 0xEB) { dk = 1u; cont = land + i + 6; }
            if (dk || i < 8u || land[i - 8] != 0x59 || land[i - 7] != 0x9C || land[i - 6] != 0x41 || land[i - 5] != 0xBB) continue;
            for (unsigned wi = 0; wi < 3u && !dk; wi++)
                for (unsigned ix = 0; ix < 4u && !dk; ix++) {
                    if (!wr && d == JIT_RDSTUB_DISP(4u + (wi * 2u + c3) * 4u + ix))  { dk = 2u; dwi = wi; ddead = (ix & 2u) ? 1u : 0u; cont = land + i + 6; }
                    if (wr && d == JIT_WFSTUB_DISP(WF_DEV(wi, c3, ix)))             { dk = 3u; dwi = wi; ddead = (ix & 2u) ? 1u : 0u; cont = land + i + 6; }
                }
        }
    }
    /* ★§win-devx (2026-10-04, 사용자 설계) — 장치면 이 자리 판정 코드 «안에서» 접근을 끝낸다 (착지 · 본문 사본 B · 뒤 스텁을 안 탄다).
     *   폴트를 낸 것은 이 자리 본문의 첫 명령이고, 이 자리가 나중에 실행하는 것도 바이트 그대로 그 명령이다 — 그래서 패치 때 그
     *   명령을 해석해 둔다: 메모리 피연산자가 `[rsi]` 하나(변위 0 · 색인 없음) · 폭 1·2·4 · 분기 아님 · RSI 외 우리가 깨는 RDI·R11 을
     *   안 읽음.  장치일 때: 읽기·RMW 면 장치 값을 scratch 로 → 첫 명령의 사본을 `[rsi = &scratch]` 로 → 쓰기·RMW 면 scratch 를
     *   장치에 커밋 → 본문의 나머지(첫 명령 다음)로.  모양이 아니면 옛 길(dk · 착지). */
    unsigned dx = 0u, dxw = 0u, dxlen = 0u;                                  /* dx: 1 읽기 · 2 쓰기 · 3 RMW */
    {
        /* ★§win-frag — 폴트 명령의 사실은 해독하지 않는다: 앞 구멍이 번역 시점에 아는 것(굽기가 적은 `wfa`·`wfl`)을 꼬리의 nop8
         *   (`0F 1F 84 [wfl] [wfa] …`)에 실어 두었다 — 패치 «전» 에 읽는다.  0 이면 사실 없음 (자리 판정이 장치 직행을 안 낸다). */
        const UINT8 pl_wfl = t[3], pl_wfa = t[4];
        const unsigned w_ = pl_wfa & 0xFu;
        if (body == t + (np ? WIN_VM_TAIL - 1u : WIN_VM_TAIL) && body[0] == JIT_WSEG && pl_wfa
                && !(pl_wfa & (JE_WFA_SELF | JE_WFA_REGBAD)) && (w_ == 1u || w_ == 2u || w_ == 4u)) {
            const BOOLEAN rd_ = (pl_wfa & JE_WFA_RD) != 0, wr_ = (pl_wfa & JE_WFA_WR) != 0;
            dx = (rd_ && wr_) ? 3u : wr_ ? 2u : rd_ ? 1u : 0u;
            dxw = w_; dxlen = pl_wfl & 0xFu;
            if (dxlen < 2u) dx = 0u;
            if ((dx == 2u || dx == 3u) && !wr) dx = 0u;                      /* 쓰기 폴트가 아닌데 쓰는 명령 — 태그 칸이 어긋난다 */
            if (dx == 1u && wr) dx = 0u;
            /* 쓰기·RMW 는 재료 바로 뒤가 중간 구멍의 `jmp done` 일 때만: 커밋을 여기서 한 번 하므로 그 뒤에 게스트 쓰기가 남으면
             *   그것은 scratch 에만 간다.  읽기는 재료 뒤에 게스트 자리 접근이 없다 (재료가 그 접근이다). */
            if ((dx == 2u || dx == 3u) && body[dxlen] != 0xE9u) dx = 0u;
        }
    }
    /* ★§dev-direct 의 자격 (`jit_dev_direct_ok`) — 계측이 영역 입구에 사는 판(JIT_RECORD/REPLAY · dev-stat · mem-stat)은 이 자리도
     *   장치를 썽크로 직행하지 않는다 (썽크는 `region_read` 의 기록 훅을 안 지난다 — §stub2 비창 꼬리와 같은 규칙).  그 판은
     *   읽기 장치 갈래(dk 2·3 · dx)를 안 짓고 착지(옛 길 → 잎)로 둔다. */
    if (!jit_dev_direct_ok()) { dx = 0u; if (dk >= 2u) dk = 0u; }
    /* ★§win-devx — 썽크의 var 대피 여부는 착지가 부르던 스텁의 셸 색인(novar 비트)을 따른다: 옛 길도 읽기 썽크는 본문 «앞», 쓰기
     *   썽크는 본문 «뒤» 에 불렀고 새 길도 순서가 같다 — 컴파일러의 «그 자리 뒤에 var 를 안 읽는다» 판정이 덮는 범위가 같다.
     *   못 찾으면 대피 판 (보수). */
    unsigned dxdead = 0u;
    if (dx) {
        const unsigned c3 = cpl3 ? 1u : 0u, wi_ = dxw == 1u ? 0u : dxw == 2u ? 1u : 2u;
        BOOLEAN f_ = FALSE;
        for (unsigned i = 0; i + 6u <= 192u && !f_; i++) {
            if (land[i] != 0xFF || land[i + 1] != 0x95) continue;
            INT32 d; memcpy(&d, land + i + 2, 4);
            for (unsigned ix = 0; ix < 4u && !f_; ix++) {
                if ((dx == 1u && d == JIT_RDSTUB_DISP(4u + (wi_ * 2u + c3) * 4u + ix)) ||
                    (dx == 3u && d == JIT_WFSTUB_DISP(WF_DEV(wi_, c3, ix))) ||
                    (dx == 2u && d == JIT_WBSTUB_DISP(WB_IX(wi_, ix, 1u)))) { f_ = TRUE; dxdead = (ix & 2u) ? 1u : 0u; }
            }
        }
    }
    const unsigned LN = (unsigned)__builtin_ctz(TLB_N);
    UINT8 cls; UINT8 *r = jit_code_alloc_nogrow(16u + 640u, &cls);   /* 판정 ≈ 160 B · 장치 갈래 +≈ 70~230 B */
    if (!r) return FALSE;
    jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
    e.buf = r + 16; e.cap = (UINT32)g_jit_class_bytes[cls] - 16u - 4u;   /* 끝 4 바이트 = §wsite-decay 색인 */
    UINT32 wix = WSD_NONE;
    { if (g_wsd_nfree) wix = g_wsd_free[--g_wsd_nfree]; else if (g_wsd_hi < WSD_N) wix = g_wsd_hi++; else g_wsd_full++; }
    const BOOLEAN wsd = (BOOLEAN)(wix != WSD_NONE);   /* DEV 갈래를 늘 짓는다 (dk·dx 가 없어도) — 표식이 거기 선다 */
    UINT32 slow[2]; int ns = 0;
    g_je_no_bmi2 = (UINT8)!g_mem_b; g_je_bmi2_bad = 0u;                        /* §win-a — A 판 호스트의 판정은 BMI2 없이 */
    if (np) je_push_reg(&e, JR_RCX);                                           /* 입구 모양을 맞춘다: [rsp] = 게스트 RCX */
    if (v & 4u) jit_emit_zdw_low_mark(&e);                                     /* §zdw — ZD 창에서 고친 자리: 하한 아래를 게이트 실패로 */
    /* ★§win-devx 빠른 장치 판정 — TLB 꼬리(`jit_emit_res_tail_b_live`)와 같은 꼴: 색인 · P = (lin + w−1) 의 페이지(폭은 해석한 첫
     *   명령에서 — 걸침이 같은 비교에 접힌다) · diff = P − 태그 · `lea ecx,[rcx+2]`(태그 = P|DEV 면 32 비트로 0) · 64 비트로 세그 게이트
     *   (RSI 상위)를 더한다 → 0 ⇔ 장치 ∧ 걸침 없음 ∧ 게이트 통과.  분기 하나(뒤집은 꼬리: 통과면 떨어진다).  아니면 일반 판정. */
    UINT32 fdev = 0, dev = 0;
    jx_open(&e);                                                               /* §stub-a — A 판 괄호 (출구마다 푼다) */
    if (dx) {
        jx_tlb_off_lin(&e, JR_RDI, JR_RSI);                                    /* §tlb-hash */
        je_load_abs64(&e, JR_RCX, (UINT64)(UINTN)&g_tlb_base); je_lea_bi(&e, 8u, JR_RDI, JR_RDI, JR_RCX, 0);   /* §tlb-ctx */
        je_lea_bi(&e, 4u, JR_R11, JR_RSI, JR_NONE, (int)dxw - 1);
        jx_cnt(&e, JR_RCX, 12u); jx_shx(&e, 5u, 4u, JR_R11, JR_R11, 12u, JR_RCX); jx_shx(&e, 4u, 4u, JR_R11, JR_R11, 12u, JR_RCX);
        je_load_d(&e, JR_RCX, 4u, JR_RDI, toff);
        je_not(&e, 4u, JR_RCX);
        je_lea_bi(&e, 4u, JR_RCX, JR_R11, JR_RCX, 1);                          /* ecx = P − 태그 */
        je_u8(&e, 0x8D); je_u8(&e, 0x49); je_u8(&e, 0x02);                     /* lea ecx,[rcx+2] — 장치면 0 (32 비트) */
        ja_hi_part(&e, JR_R11, JR_RSI, JR_R11);                                /* r11 = 게이트 (RSI 상위 << 32) */
        /* ★게이트를 아래로 내린다 (2026-11-11 · tcpuzdw zd_smcb 로 찾음): 실패값 상위 1…1 을 «<< 32» 그대로 더하면 합의 최상위 비트가
         *   서서 아래 «(합 − 1) >> 63» 이 그것을 «통과» 로 읽는다 — 세그 게이트가 실패한 쓰기가 장치 직행으로 가서 #GP/#SS 없이 써졌다.
         *   내린 뒤의 합은 2^33 아래라 0 ⇔ 둘 다 0 이 «(합 − 1) >> 63» 으로 맞게 뒤집힌다.  A 판은 괄호 (pushfq) 안이라 shr 이 된다. */
        if (g_mem_b) je_rorx(&e, 8u, JR_R11, JR_R11, 32u); else je_shift_ri(&e, 5u, 8u, JR_R11, 32u);
        je_lea_bi(&e, 8u, JR_RCX, JR_RCX, JR_R11, 0);                          /* 합 — 둘 다 0 일 때만 0 (2^33 아래) */
        je_lea_d64(&e, JR_RCX, JR_RCX, -1);                                    /* 뒤집기: rcx = (rcx − 1) >> 63 (통과 = 1) */
        jx_shift_i(&e, 5u, 8u, JR_RCX, JR_RCX, 63u, JR_R11);
        fdev = jx_out_if_rcx(&e);                                              /* 통과 → 장치 블록 · 아니면 일반 판정 */
    }
    ja_hi_part(&e, JR_RCX, JR_RSI, JR_RCX);                                    /* 세그 게이트 (RSI 상위) */
    slow[ns++] = jx_out_if_rcx(&e);
    je_u8(&e, 0x44); je_u8(&e, 0x8D); je_u8(&e, 0x5E); je_u8(&e, 0x0F);         /* lea r11d,[rsi+15] — 걸침 (보수) */
    jx_cnt(&e, JR_RCX, 12u);
    jx_shx(&e, 5u, 4u, JR_R11, JR_R11, 12u, JR_RCX);
    jx_shx(&e, 5u, 4u, JR_RDI, JR_RSI, 12u, JR_RCX);
    je_not(&e, 4u, JR_RDI);
    je_lea_bi(&e, 4u, JR_RCX, JR_R11, JR_RDI, 1);                              /* ecx = P15 − P0 */
    slow[ns++] = jx_out_if_rcx(&e);
    jx_tlb_off_pg(&e, JR_RDI, JR_R11);                                         /* rdi = &g_tlb[TLB_IDX(P)] (§tlb-hash) */
    je_load_abs64(&e, JR_RCX, (UINT64)(UINTN)&g_tlb_base); je_lea_bi(&e, 8u, JR_RDI, JR_RDI, JR_RCX, 0);
    jx_shift_i(&e, 4u, 4u, JR_R11, JR_R11, 12u, JR_RCX);                       /* r11d = 페이지 주소 */
    je_load_d(&e, JR_RCX, 4u, JR_RDI, toff);
    je_not(&e, 4u, JR_RCX);
    je_lea_bi(&e, 4u, JR_RCX, JR_R11, JR_RCX, 1);                              /* ecx = P − 태그 */
    {   UINT32 hit;
        je_u8(&e, 0xE3); hit = e.len; je_u8(&e, 0);                             /* jrcxz HIT */
        if (dk || dx || wsd) { je_u8(&e, 0x8D); je_u8(&e, 0x49); je_u8(&e, 0x02);     /* lea ecx,[rcx+2] — 태그 = P | DEV 이면 0 */
                  je_u8(&e, 0xE3); je_u8(&e, g_mem_b ? 5u : 6u); jx_close(&e); je_jmp_abs32(&e, land);   /* 아니면 착지 */
                  jx_close(&e); dev = je_jmp_fwd(&e); }
        else { jx_close(&e); je_jmp_abs32(&e, land); }                         /* 태그 불일치 → 착지 */
        e.buf[hit] = (UINT8)(e.len - hit - 1u); }
    /* HIT — RSI = hostpg + (lin & 0xFFF) · 게스트 RCX 되돌림 · 본문 */
    jx_cnt(&e, JR_RCX, 20u); jx_shx(&e, 4u, 4u, JR_R11, JR_RSI, 20u, JR_RCX); jx_shx(&e, 5u, 4u, JR_R11, JR_R11, 20u, JR_RCX);
    jx_close(&e);
    je_load_d(&e, JR_RSI, 8u, JR_RDI, (int)offsetof(tlb_ent_t, hostpg));
    je_lea_bi(&e, 8u, JR_RSI, JR_RSI, JR_R11, 0);
    if (t[4] & JE_WFA_REGBAD) je_load_d(&e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);   /* 값 레지스터 R11 (스택 쓰기) — 판정이 깼다: 칸에서 되올린다 */
    je_pop_reg(&e, JR_RCX);
    je_jmp_abs32(&e, body);
    if (dk || dx || wsd) {                                                     /* DEV — 감시 세대 (§pte-watch D) 뒤 장치 일 */
        je_patch_fwd(&e, dev);
        if (fdev) je_patch_fwd(&e, fdev);                                      /* 빠른 장치 판정도 여기로 (RDI = &항목 · RSI 그대로) */
        if (wsd) {                                                             /* §wsite-decay 표식 — mov byte [r11], 1 (RCX·R11 은 아래가 덮는다 · 플래그 무관) */
            je_movabs(&e, JR_R11, (UINT64)(UINTN)&g_wsd_hit[wix]);
            je_u8(&e, 0x41); je_u8(&e, 0xC6); je_u8(&e, 0x03); je_u8(&e, 0x01);
        }
        je_load_d(&e, JR_RCX, 4u, JR_RDI, (int)offsetof(tlb_ent_t, wgen));
        je_not(&e, 4u, JR_RCX);
        je_movabs(&e, JR_R11, (UINT64)(UINTN)&g_pte_gen);
        je_load_d(&e, JR_R11, 4u, JR_R11, 0);
        je_lea_bi(&e, 4u, JR_RCX, JR_R11, JR_RCX, 1);                          /* ecx = gen − 항목 세대 */
        je_u8(&e, 0xE3); je_u8(&e, 5u); je_jmp_abs32(&e, land);                /* 낡았다 → 착지 (일반 길이 PTE 를 되읽는다) */
        UINT32 dxj = 0;
        if (dx) {                                                              /* §win-devx — SMC 보호 코드 페이지는 옛 길 (블록 자기 수정 이탈이 뒤 스텁에 있다).
                                                                                *   코드 페이지 항목은 호스트 포인터가 있고(쓰기만 DEV) 진짜 장치는 없다 — 같은 줄의 hostpg 하나로 가른다. */
            je_load_d(&e, JR_RCX, 8u, JR_RDI, (int)offsetof(tlb_ent_t, hostpg));
            {   UINT32 o_ = 0; je_u8(&e, 0xE3); o_ = e.len; je_u8(&e, 0);     /* jrcxz devx */
                UINT32 skip_ = je_jmp_fwd(&e);                                 /* 코드 페이지 → 아래 옛 길 */
                e.buf[o_] = (UINT8)(e.len - o_ - 1u);
                dxj = je_jmp_fwd(&e);
                je_patch_fwd(&e, skip_); }
        }
        if (!dk) je_jmp_abs32(&e, land);
        else if (dk == 1u) {                                                        /* wnf 의 일 — 들어올 때 RSI 상위(게이트) = 0 이 확인됐다 */
            je_store_d(&e, JR_RSI, 8, JR_BASE, JIT_PKEEP_DISP(0));             /* KEEP<4>[0] = lin */
            je_store_d(&e, JR_RDI, 8, JR_BASE, JIT_PKEEP_DISP(2));             /* KEEP<8>[2] = &항목 (뒤 스텁 → 쓰기 썽크) */
            je_movabs(&e, JR_RSI, (UINT64)(UINTN)&g_jit_memscratch);
        } else {                                                               /* rd · RMW 장치 스텁의 일 — 착지의 `pop rcx ; pushfq` 와 스텁 안 높이 */
            jea_t Jd; __builtin_memset(&Jd, 0, sizeof Jd); Jd.w = (UINT8)(1u << dwi); Jd.seg = VM_SEG_DS;
            je_pop_reg(&e, JR_RCX);
            je_u8(&e, 0x9C);                                                   /* pushfq — 착지가 call 뒤에 popfq 한다 */
            je_u8(&e, 0x48); je_u8(&e, 0x8D); je_u8(&e, 0x64); je_u8(&e, 0x24); je_u8(&e, 0xF8);   /* lea rsp,[rsp-8] — 스텁 안 높이 (C 정렬) */
            jit_emit_dev_direct_get(&e, &Jd, dk == 3u, (UINT8)(ddead ? JIT_MEMF_NOVAR : 0u));
            je_u8(&e, 0x48); je_u8(&e, 0x8D); je_u8(&e, 0x64); je_u8(&e, 0x24); je_u8(&e, 0x08);   /* lea rsp,[rsp+8] */
        }
        if (dk) je_jmp_abs32(&e, cont);                                        /* 착지의 «검사 뒤» (그 스텁의 call 다음) */
        if (dx) {                                                              /* §win-devx — 장치 접근을 여기서 끝낸다.  [rsp] = 게스트 RCX · RSI = lin · RDI = &항목 */
            const UINT8 wi_ = (UINT8)(dxw == 1u ? 0u : dxw == 2u ? 1u : 2u);
            je_patch_fwd(&e, dxj);
            if (dx == 1u || dx == 3u) {                                        /* 장치 값 → scratch (RMW 면 썽크가 KEEP 를 세운다) */
                je_u8(&e, 0x9C);                                               /* pushfq — 게스트 플래그 (C 가 깬다) · 호출처 RSP ≡ 0 */
                je_movabs(&e, JR_R11, (UINT64)(UINTN)jit_dev_thunk_get(wi_, dx == 3u ? 1u : 0u, dxdead));
                je_call_reg(&e, JR_R11);
                je_movabs(&e, JR_R11, (UINT64)(UINTN)&g_jit_memscratch);
                je_store_d(&e, JR_RSI, 8, JR_R11, 0);
                je_u8(&e, 0x9D);                                               /* popfq */
            } else {                                                           /* 쓰기만 — 커밋 썽크가 읽을 lin · 항목 (플래그 무관 저장뿐) */
                je_store_d(&e, JR_RSI, 8, JR_BASE, JIT_PKEEP_DISP(0));
                je_store_d(&e, JR_RDI, 8, JR_BASE, JIT_PKEEP_DISP(2));
            }
            je_pop_reg(&e, JR_RCX);                                            /* 게스트 RCX — 첫 명령이 읽을 수 있다 */
            je_movabs(&e, JR_RSI, (UINT64)(UINTN)&g_jit_memscratch);
            for (unsigned i_ = 1; i_ < dxlen; i_++) je_u8(&e, body[i_]);       /* 첫 명령의 사본 (gs 를 벗긴다) — [rsi] = scratch */
            if (dx == 2u || dx == 3u) {                                        /* scratch → 장치 (플래그 보존 · C 정렬) */
                je_u8(&e, 0x9C);
                je_u8(&e, 0x48); je_u8(&e, 0x8D); je_u8(&e, 0x64); je_u8(&e, 0x24); je_u8(&e, 0xF8);   /* lea rsp,[rsp-8] */
                je_movabs(&e, JR_RSI, (UINT64)(UINTN)&g_jit_memscratch);
                if (dxw == 4u) je_mov_rm0(&e, 4, JR_RSI);                      /* ★폭에 맞춰 읽는다 — 좁은 저장 뒤 넓은 적재는 저장→적재 전달이 실패한다 */
                else           je_movx_rm0(&e, JR_RSI, (UINT8)dxw, 4, FALSE);  /* esi = [rsi] (뒤 스텁과 같은 꼴) */
                je_movabs(&e, JR_R11, (UINT64)(UINTN)jit_dev_thunk_put(wi_, dxdead));
                je_call_reg(&e, JR_R11);
                je_u8(&e, 0x48); je_u8(&e, 0x8D); je_u8(&e, 0x64); je_u8(&e, 0x24); je_u8(&e, 0x08);   /* lea rsp,[rsp+8] */
                je_u8(&e, 0x9D);
            }
            je_jmp_abs32(&e, body + dxlen);                                    /* 본문의 나머지 */
        }
    }
    /* SLOW — 게이트·걸침 출구: 항목을 lin 으로 다시 → 착지 */
    for (int i = 0; i < ns; i++) je_patch_fwd(&e, slow[i]);
    jx_open(&e); jx_tlb_off_lin(&e, JR_RDI, JR_RSI); jx_close(&e);            /* §tlb-hash */
    je_load_abs64(&e, JR_RCX, (UINT64)(UINTN)&g_tlb_base); je_lea_bi(&e, 8u, JR_RDI, JR_RDI, JR_RCX, 0);
    je_jmp_abs32(&e, land);
    g_je_no_bmi2 = 0u;
    if (g_je_bmi2_bad) jit_strict_die("§win-a", "A 판 자리 전용 판정이 BMI2 를 냈다");
    const INT64 rel = (INT64)(UINTN)e.buf - (INT64)(UINTN)(t + 5);
    if (e.overflow || rel != (INT64)(INT32)rel) {
        g_winvm_site_fail++; if (wsd) g_wsd_free[g_wsd_nfree++] = wix; jit_code_free(r, cls); return FALSE; }
    if (e.len > g_winvm_site_maxlen) g_winvm_site_maxlen = e.len;
    *(UINT8 **)(void *)r = b->wsite; r[8] = cls; b->wsite = r;
    memcpy(r + 9, t, 5u);                                      /* 원래 nop8 머리 (자리 사실 wfl·wfa 를 싣는다) — `wsd_undo` 가 되돌린다 */
    {   const UINT16 toff_ = (UINT16)(t - (UINT8 *)(void *)b->fn); memcpy(r + 14, &toff_, 2u); }
    memcpy(r + g_jit_class_bytes[cls] - 4u, &wix, 4u);
    if (wsd) { g_wsd_rec[wix] = r; g_wsd_blk[wix] = b; g_wsd_hit[wix] = 1u; }
    {   const INT32 r32 = (INT32)rel;
        memcpy(t + 1, &r32, 4); t[0] = 0xE9; }                                 /* nop8 머리 → jmp rel32 (착지 rel24 · pop rcx · gs 는 안 밟힌다) */
    body[0] = 0x3E;                                            /* §mat-hole — 폴트 자리 명령 gs → ds: 이 자리는 이제 늘 판정을 지나 호스트 포인터로 온다 */
    g_winvm_site_own++; if (dx) g_winvm_site_dk[3]++; else if (dk) g_winvm_site_dk[dk - 1u]++;
    return TRUE;
}
static void jit_build_procs(void)
{
    /* 스텁 페이지 «뒤» 에 잇는다 — `jit_build_res_slow_stubs` 가 끝낸 pos 를 이어받는다. */
    UINT32 cap = JIT_STUB_PAGES * 4096u, pos = g_jit_stub_pos;
    unsigned built = 0;
    for (unsigned i = 0; i < DSL_PROC_MEM_GET_N; i++) {
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        int ok_ = g_dsl_proc_mem_get[i](&e);
        if (!ok_ || e.overflow) {
            serial_printf("[jit] §proc mem_get[%u]: ok=%d overflow=%u len=%u pos=%u cap=%u\n", (UINT64)i, (INT64)ok_, (UINT64)e.overflow, (UINT64)e.len, (UINT64)pos, (UINT64)cap);
            jit_strict_die("§proc mem_get", "굽기 실패 (페이지가 찼거나 emitter 거절)");
        }
        g_dsl_proc_mem_get_addr[i] = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u; built++;
    }
    for (unsigned i = 0; i < DSL_PROC_MEM_PUT_FRONT_N; i++) {
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        int ok_ = g_dsl_proc_mem_put_front[i](&e);
        if (!ok_ || e.overflow) {
            serial_printf("[jit] §proc mem_put_front[%u]: ok=%d overflow=%u len=%u pos=%u cap=%u\n", (UINT64)i, (INT64)ok_, (UINT64)e.overflow, (UINT64)e.len, (UINT64)pos, (UINT64)cap);
            jit_strict_die("§proc mem_put_front", "굽기 실패 (페이지가 찼거나 emitter 거절)");
        }
        g_dsl_proc_mem_put_front_addr[i] = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u; built++;
    }
    for (unsigned i = 0; i < DSL_PROC_MEM_PUT_BACK_N; i++) {
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        int ok_ = g_dsl_proc_mem_put_back[i](&e);
        if (!ok_ || e.overflow) {
            serial_printf("[jit] §proc mem_put_back[%u]: ok=%d overflow=%u len=%u pos=%u cap=%u\n", (UINT64)i, (INT64)ok_, (UINT64)e.overflow, (UINT64)e.len, (UINT64)pos, (UINT64)cap);
            jit_strict_die("§proc mem_put_back", "굽기 실패 (페이지가 찼거나 emitter 거절)");
        }
        g_dsl_proc_mem_put_back_addr[i] = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u; built++;
    }
    for (unsigned i = 0; i < DSL_PROC_MEM_DEV_N; i++) {
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        int ok_ = g_dsl_proc_mem_dev[i](&e);
        if (!ok_ || e.overflow) {
            serial_printf("[jit] §proc mem_dev[%u]: ok=%d overflow=%u len=%u pos=%u cap=%u\n", (UINT64)i, (INT64)ok_, (UINT64)e.overflow, (UINT64)e.len, (UINT64)pos, (UINT64)cap);
            jit_strict_die("§proc mem_dev", "굽기 실패 (페이지가 찼거나 emitter 거절)");
        }
        g_dsl_proc_mem_dev_addr[i] = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u; built++;
    }
    { const char *e_ = getenv("HYB_THUNK_PAGES"); g_hyb_thunk_pg_on = e_ && *e_ && *e_ != '0'; }   /* 진단 — 굽기 전에 */
    g_hyb_thunk_count = (g_hyb_meter != 0);                              /* §hyb-hvt — 부팅 때 계측 판이면 계수 판으로 */
    for (unsigned t_ = 0; t_ < 18u; t_++) {                              /* §dev-direct 썽크 — 폭 3 × (읽기·RMW·쓰기) × dead 2 */
        unsigned wi = t_ % 3u, kind = (t_ / 3u) % 3u, dead = t_ / 9u;
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        jit_emit_dev_thunk(&e, wi, kind == 2u, kind == 1u, (BOOLEAN)dead);
        if (e.overflow) jit_strict_die("§dev-direct 썽크", "페이지가 찼다");
        if (kind == 2u) g_dev_thunk_put_[wi][dead] = g_jit_stub_page + pos;
        else            g_dev_thunk_get_[wi][kind][dead] = g_jit_stub_page + pos;
        /* ★§hyb-live — 자리는 계수 켬 · 끔 두 꼴 중 긴 쪽: Hybrid 를 라이브로 켜고 끌 때 썽크를 «같은 주소» 에 다시 굽는다
         *   (주소는 스텁 · proc · 번역된 블록에 박혀 있다).  일반 판에서는 빈자리일 뿐 — 실행 비용 없음.
         *   ★예전엔 고정 여유 64 B — 윈도우 박스에서 JIT_ONLY → HYBRID 라이브 전환이 «자리가 모자라다» 로 얼었다 (2026-12-08 사용자 · DOOM2).
         *   이제 다른 꼴을 시험 버퍼에 구워 잰다 (꼴이 바뀌어도 맞는다). */
        UINT32 cap_ = e.len;
        {
            static UINT8 trial_[1024];
            BOOLEAN keep_ = g_hyb_thunk_count;
            g_hyb_thunk_count = !keep_;
            jit_emit_t t = { trial_, 0, sizeof trial_, 0, 0, 0 };
            jit_emit_dev_thunk(&t, wi, kind == 2u, kind == 1u, (BOOLEAN)dead);
            g_hyb_thunk_count = keep_;
            if (t.overflow) jit_strict_die("§hyb-live", "썽크 다른 꼴이 시험 버퍼 (1 KB) 를 넘는다");
            if (t.len > cap_) cap_ = t.len;
        }
        g_dev_thunk_at[t_] = g_jit_stub_page + pos;
        g_dev_thunk_cap[t_] = cap_;
        pos = (pos + cap_ + 15u) & ~15u;
    }
    for (unsigned wi = 0; wi < 5u; wi++)                                 /* §rd-stub — proc 표 */
        for (unsigned sg = 0; sg < 6u; sg++)
            for (unsigned pe = 0; pe < 2u; pe++)
                g_rd_proc_tab[wi * 12u + sg * 2u + pe] = jit_proc_addr_mem_get(wi, sg, 0u, pe);
    for (unsigned wi = 0; wi < 5u; wi++)                                 /* §w-stub — proc 표 */
        for (unsigned sg = 0; sg < 6u; sg++)
            for (unsigned r = 0; r < 2u; r++)
                for (unsigned pe = 0; pe < 2u; pe++) {
                    g_wf_proc_tab[wi * 24u + sg * 4u + r * 2u + pe] = jit_proc_addr_mem_put_front(wi, sg, r, pe);
                    g_wb_proc_tab[wi * 24u + sg * 4u + r * 2u + pe] = jit_proc_addr_mem_put_back(wi, sg, r, pe);
                }
    g_je_no_bmi2 = (UINT8)!g_mem_b; g_je_bmi2_bad = 0u;              /* §win-a — A 판 호스트가 부르는 스텁은 BMI2 없이 */
    {   static const UINT8 ws3_[3] = { 1u, 2u, 4u }, ws5_[5] = { 1u, 2u, 4u, 6u, 8u };
        for (unsigned t_ = 0; t_ < 34u + 40u; t_++) {
            jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
            if (t_ < 6u)       jit_emit_wnf_stub(&e, ws3_[t_ / 2u], (BOOLEAN)(t_ % 2u));
            else if (t_ < 10u) jit_emit_wf_stub(&e, FALSE, 1u, FALSE, t_ - 6u);
            else if (t_ < 34u) { unsigned d = t_ - 10u; jit_emit_wf_stub(&e, TRUE, ws3_[(d / 4u) / 2u], (BOOLEAN)((d / 4u) % 2u), d % 4u); }
            else               { unsigned d = t_ - 34u; jit_emit_wb_stub(&e, ws5_[(d / 2u) / 4u], (d / 2u) % 4u, (BOOLEAN)(d % 2u)); }
            if (e.overflow) jit_strict_die("§w-stub", "페이지가 찼다");
            if (t_ < 34u) g_wf_stub[t_] = g_jit_stub_page + pos; else g_wb_stub[t_ - 34u] = g_jit_stub_page + pos;
            pos = (pos + e.len + 15u) & ~15u;
        } }
    for (unsigned t_ = 0; t_ < 28u; t_++) {                              /* §rd-stub — 일반 4 · 장치 우선 (폭 3 × cpl3 2) × 셸 4 */
        static const UINT8 ws_[3] = { 1u, 2u, 4u };
        BOOLEAN dev = t_ >= 4u;
        unsigned d = dev ? t_ - 4u : 0u, ix = dev ? (d % 4u) : t_;
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        jit_emit_rd_stub(&e, dev, ws_[(d / 4u) / 2u], (BOOLEAN)((d / 4u) % 2u), ix);
        if (e.overflow) jit_strict_die("§rd-stub", "페이지가 찼다");
        g_rd_stub[t_] = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u;
    }
    g_je_no_bmi2 = 0u;
    if (g_je_bmi2_bad) jit_strict_die("§win-a", "A 판 호스트의 읽기·쓰기 스텁이 BMI2 를 냈다");
    for (unsigned f = 0; f < 8u; f++) {
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        jit_emit_proc_shell_body(&e, (BOOLEAN)(f & 1u), (BOOLEAN)((f >> 1) & 1u), (BOOLEAN)(f >> 2));
        if (e.overflow) jit_strict_die("§proc 셸", "페이지가 찼다");
        if (f < 4u) g_jit_proc_shell[f] = g_jit_stub_page + pos;
        else        g_jit_proc_shell_poison[f - 4u] = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u;
    }
    {   /* ★§x87m-res — 걸친 x87 저장의 되쓰기 (드물다: 페이지 경계에 걸친 FST/FIST/FSTP/FBSTP).  자리(레시피 12)가
         *   `mov rdi,rcx`(게스트 ECX 대피) 뒤 예약이 있을 때만 `call r11` 로 온다.  진입 RSP ≡ 8.
         *   ECX 를 되돌리고 · 플래그를 지키고(pushfq — 정렬도 맞는다) · 집 여덟을 파일로 · C 겹 · 집 되올림 ·
         *   RDI = 게스트 ECX 로 돌아간다 (자리의 `mov rcx,rdi` 가 그대로 맞는다). */
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        je_mov_rr64(&e, JR_RCX, JR_RDI);
        je_u8(&e, 0x9C);                                          /* pushfq */
        je_flush_homes(&e);
        je_mov_rr64(&e, JR_RDI, JR_BASE);
        je_movabs(&e, JR_RAX, JIT_C_ADDR(jit_x87_stage_commit));
        je_call_reg(&e, JR_RAX);
        je_load_homes(&e);
        je_u8(&e, 0x9D);                                          /* popfq */
        je_mov_rr64(&e, JR_RDI, JR_RCX);
        je_u8(&e, 0xC3);
        if (e.overflow) jit_strict_die("§x87m-res 스텁", "페이지가 찼다");
        g_jit_x87_wb_stub = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u;
    }
    g_jit_stub_pos = pos;
    jit_build_op_procs();                                        /* §op-proc — 이어서 굽는다 (g_jit_stub_pos 를 올린다) */
    JLOGF("[jit] §proc: mem_get·put_front·put_back·dev %u 벌 + 셸 8 굽음 (4 + 검증판 4) — 스텁 페이지 %u/%u B\n",
          (UINT64)built, (UINT64)pos, (UINT64)cap);
}


/* ── dslc 산출물 — proc 방출 함수 (build/dsl_*_emit.inc) ── */
#include "dsl_alu2_emit.inc"

#include "dsl_unary_emit.inc"

#include "dsl_div_emit.inc"

#include "dsl_string_emit.inc"
#include "dsl_strio_emit.inc"

#define JED_WI(w) ((w) == 1 ? 0u : (w) == 2 ? 1u : 2u)

#include "dsl_stack_emit.inc"

#include "dsl_segload_emit.inc"

#include "dsl_frame_emit.inc"

/* ── ★직접 엣지 — E 종결자의 «둘째 자리» 재료 (DESIGN-CHAIN §1·§2-c) ─────────────────────────────────────
 * 방출기의 E 종결자(jcc·jmp rel·call rel·loop·jcxz)가 번역 시간 rip 둘을 여기 적고, 번역 꼬리가 그것으로 엣지를 낸다.
 * 값은 낸 코드가 커밋하는 rip 과 «같은 식» 이다: 폴스루 = 진입+cum+ilen 을 CS.D 로, taken = +disp 를 오퍼랜드 폭으로 감는다.
 * 감겨서 다른 페이지가 되면 같은-페이지 판정이 저절로 걸러 낸다. */
static UINT8  g_xlate_straddle;                /* §straddle-tail — 번역이 정한 값, publish 가 b->straddle·tail_pg 에 */
static UINT32 g_xlate_tail_pg;
/* ★«같은 블록 안 점프» (DESIGN-CHAIN §7-f): jcc/jmp 의 목적지가 이 블록 안의 «이미 낸» 명령 시작(k′ ≤ k)이면 블록을
 *   끊지 않고 호스트 jcc/jmp 로 그 명령의 호스트 오프셋에 뛴다.  명령마다 «낼 때의 상태» 를 적어 두고(호스트 오프셋 · flags_live ·
 *   fpu_live), 뛰는 자리가 목적지의 계약을 그대로 맞춘다 (죽음→죽음 0 · 살아→살아 0 · 살아→죽음 merge 7 · 죽음→살아 load 7).
 *   뒤로 가는 팔은 홉을 안 지나므로 초인종(`g_jit_exit`)을 스스로 본다 — 뒤로 가는 직접 엣지와 같은 물음이고, 울리면
 *   rip = 목적지 · JUMPED 로 나간다.  cap=1(markverify·TF 단일 스텝)·그림자 열림에선 안 낸다. */
static UINT32 g_xlate_hoff[JIT_MAX_INSN + 1u];      /* 명령 k 의 호스트 오프셋 (블록 기준 — 머리 뒤 · §9.18) */
static UINT8  g_xlate_fpu[JIT_MAX_INSN + 1u];       /* 명령 k 진입 때 fpu_live */
/* 블록 안 점프를 내도 되나 — 소비처 (`jit_fast` 의 뒤로 가는 JMP/Jcc rel) 가 본다 (§9.5): 블록 상수 (단일 스텝 · markverify 아님 — 블록
 *   시작에 한 번) && 그림자가 닫혔다 (그림자가 바뀔 때만 갱신). */
static BOOLEAN g_xlate_inblock_blk, g_xlate_shadow_open;
static UINT64 g_jit_inblock_emit, g_jit_inblock_bell;   /* §inblock 실측 (JIT_STATS): 낸 뒤로 점프 · 초인종 이탈 */
static UINT64  g_jit_edge_blocks, g_jit_edge_links, g_jit_edge_unlinks, g_jit_edge_stale, g_jit_edge_nolink;   /* §edge 실측 (JIT_STATS) */
static UINT64  g_jit_lq_recs;                     /* §link-now — 드라이버가 부른 즉시 링크 (JIT_STATS) */
/* ══ ★§gl — 출구 자리의 «직전 목적지» 칸 (guarded link) ═══════════════════════════════════════════════════════════════
 * 엣지로 못 잇는 출구(간접 ret·jmp/call r/m · far/int/iret · 다른 페이지로 가는 E 팔·직선 끝)는 드라이버 홉(조회 ≈115 명령)을
 * 지난다.  출구마다 칸 하나에 «지난번에 이 출구 다음에 돈 블록» 의 열쇠(rip·CS.base·TLB 항목·프레임·슬롯·gpa)를 두고, 출구는
 * `mov edi, 칸 ; call [GLCHK] ; jmp [r8 + fn]` 만 낸다.  GLCHK(드라이버 페이지의 공용 루틴)는 드라이버 조회가 볼 것을 칸과 대조한다:
 * rip · (겹이 모드를 더럽혔으면 모드 재계산 · TF · 그림자 · RF) · CS.base · CS 한계 · 사상(PG: TLB 읽기 태그 + 프레임 / PG=0: A20) ·
 * 슬롯의 열쇠(tag·rip·모드·valid·세대) · 초인종 · §page-exec 도장.  맞으면 플래그를 올리고 돌아가 `jmp [r8+fn]` — 그 뛰기가 출구 «자리마다»
 * 예측된다.  안 맞으면 칸을 `g_jit_lq_pend` 에 적고 블록의 이탈값으로 드라이버에 돌아간다; 드라이버의 조회가 맞으면 그 자리에서 칸을
 * 채운다 (드라이버 페이지의 asm — C 호출 없음).  ★칸은 코드를 안 고치므로 되돌리기가 없다 — 목표가 죽거나 슬롯이 바뀌면 슬롯 열쇠
 * 대조에서 빗나간다.  `JIT_GL=0` 이 대조군.
 * ★칸은 «목적지 캐시» 일 뿐 출구에 매이지 않는다 — 대조가 목적지의 열쇠를 다 보므로 두 출구가 한 칸을 나눠 써도 틀린 블록으로 뛰지
 *   않는다 (빗나갈 뿐).  빗나갈 때 갈 출구의 탈출(EXIT)은 GLCHK 가 복귀 주소에서 센다.  그래서 칸은 작은 풀(`GL_POOL_N`)에서 번역
 *   순서대로 돌려쓴다 — 최근 번역한 출구의 칸이 한데 모인다.  ★블록 슬롯마다 칸(64 MB, 해시로 흩어짐)이던 판은 출구가 수만 개인
 *   PT32 에서 GLCHK 마다 다른 페이지의 칸을 읽어 dTLB 워크 +30 % · IPC 0.84 → 0.67 로 오히려 0.385 → 0.33 이었다 (2026-10-12). */
typedef struct {
    UINT32 rip, base, tlb, frame, slot, gpa, pex, a20;   /* 열쇠 · tlb/slot/pex 는 아래 2 GB 의 포인터 (언제나 유효 — 빈 칸은 더미) */
    UINT32 tsb;                                          /* §tlb-ctx — 채울 때의 `g_tlb_base` (하위 32).  tlb 는 그 벌의 항목이라 다른 맥락에서 맞으면 안 된다 */
    UINT32 kep;                                          /* §gl-fast — 채울 때의 `g_blk_kill_ep` */
    UINT64 fn;                                           /* §gl-fast — 채울 때 목표 블록의 fn (빠른 길의 `jmp [r8 + fn]` 이 여기를 짚는다) */
    UINT8  mode;                                         /* §gl-fast — 채울 때 목표 블록의 모드 */
    UINT8  pad_[15];
} jit_gl_cell_t;
_Static_assert(sizeof(jit_gl_cell_t) == 64u, "§gl 칸 = 캐시 줄 하나");
_Static_assert(offsetof(jit_gl_cell_t, kep) == 36u && offsetof(jit_gl_cell_t, fn) == 40u && offsetof(jit_gl_cell_t, mode) == 48u, "§gl-fast 칸 자리");
#define GLC_RIP   0
#define GLC_BASE  4
#define GLC_TLB   8
#define GLC_FRAME 12
#define GLC_SLOT  16
#define GLC_GPA   20
#define GLC_PEX   24
#define GLC_A20   28
#define GLC_TSB   32
#define GLC_KEP   36
#define GLC_FN    40
#define GLC_MODE  48
static BOOLEAN        g_jit_gl_on;
#define GL_POOL_N 32768u                                  /* 2 MB */
static jit_gl_cell_t *g_gl_cells;                       /* [GL_POOL_N] — 번역 순서로 돌려쓴다 */
static UINT32         g_gl_next;
static UINT64         g_gl_exit_tmp;                     /* GLCHK 가 빗나갈 때 출구의 EXIT 주소를 두는 칸 (`jmp [r8+fn]` 이 짚는다) */
static UINT64         g_jit_glchk;                       /* GLCHK 의 주소 — 출구가 `call [abs32]` 로 부른다 */
static UINT64         g_gl_sites, g_gl_fills;            /* §gl 실측 (JIT_STATS): 낸 출구 · 드라이버가 채운 칸 */
/* 빈 칸의 포인터 셋은 더미를 가리킨다 — GLCHK 가 칸을 «언제나» 짚어도 되게 (더미 TLB 의 읽기 태그는 어떤 페이지와도 안 맞고
 *   (`TLB_TAG_NONE` — 축을 열 때 적는다), 더미 블록은 valid 0 이다). */
static tlb_ent_t      g_gl_dummy_tlb;
static jit_block_t    g_gl_dummy_blk;
static UINT32         g_gl_dummy_pex;
static BOOLEAN jit_emit_gl(jit_emit_t *e, const jit_block_t *b, UINT32 ninsn, UINT32 cyc);   /* jit_driver.inc */
static jit_gl_cell_t *jit_gl_take(const jit_emit_t *e, const jit_block_t *b);              /* jit_driver.inc */
static void jit_edge_note(UINT32 k, UINT8 ilen, INT32 disp, UINT8 tw, UINT8 fw, BOOLEAN cond)
{
    UINT32 next = g_xlate_rip + (UINT32)g_xlate_cum[k] + (UINT32)ilen;
    UINT32 tk   = next + (UINT32)disp;
    g_xs.edge_ft = (fw == 2u) ? (next & 0xFFFFu) : next;
    g_xs.edge_tk = (tw == 2u) ? (tk & 0xFFFFu) : tk;
    g_xs.edge_n  = cond ? 2u : 1u;
}

#include "dsl_bcd_emit.inc"

/* ── sysflag · sysdesc — «겹을 부르는 자리» ─────────────────────────
 * ★proc 방출 함수가 손 겹(`jit_helper_cpuid`/`jit_helper_smsw` …, `jit_helper_prim.inc`)을
 *   재배치 심볼로 부른다.  선언은 `jit_internal.h`. */
#include "dsl_sysflag_emit.inc"
#include "dsl_sysdesc_emit.inc"   /* ★기술자 부류 (LLDT/LTR · LAR/LSL) */
/* ── ★§far-pm 잎 (DESIGN-PROC §16 ③, `flow.dsl` far_pm) — «파일 계약»: proc 이 집을 파일로 내린 뒤 부르고 되올린다.
 *   명령의 스택 걸음(RET 팝 둘 · CALL 푸시 둘)을 파일에서 되돌리고 정본 헬퍼로 명령 전체를 한다 — 폴트 분류·게이트·
 *   TSS·바깥 특권·A 비트·워크가 전부 거기다.  kw = 종류(0 RET · 1 CALL · 2 JMP) | w<<4.  실패 = bail(k) —
 *   겹 스텁(`RETF_BAIL` 등)이 헬퍼의 FALSE 에 하던 것과 같은 길. */
static void far_sp_add(jit_cpu_t *c, INT32 d)
{
    if (vm_seg_is_32bit(c->seg[VM_SEG_SS])) c->gpr[4] = (UINT32)((UINT32)c->gpr[4] + (UINT32)d);
    else c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | (UINT16)((UINT16)c->gpr[4] + (UINT16)d);
}
JIT_ABI leaf_ret_t leaf_far_slow(jit_cpu_t *c, UINT64 nip, UINT64 sel, UINT64 nx, UINT64 ci, UINT64 kw)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    UINT32 kind = (UINT32)(kw & 0xFu), w = (UINT32)(kw >> 4);
    BOOLEAN ok;
    if (kind == 0u)      far_sp_add(c, -(INT32)(2u * w));          /* RET 의 팝 둘을 되돌린다 */
    else if (kind == 1u) far_sp_add(c,  (INT32)(2u * w));          /* CALL 의 푸시 둘을 되돌린다 (쓴 바이트는 헬퍼가 다시 쓴다) */
    if (kind == 0u)      ok = jit_helper_retf (c, ci, nx, w);
    else if (kind == 1u) ok = jit_helper_callf(c, nip, (sel & 0xFFFFu) | ((ci & 0xFFu) << 16), nx, w);
    else                 ok = jit_helper_jmpf (c, nip, (sel & 0xFFFFu) | ((ci & 0xFFu) << 16), nx, w);
    return ok ? LEAF_OK(g_dsl_res2[0]) : LEAF_FAIL;
}
#include "dsl_flow_emit.inc"      /* ★종결자 (rip 은 값이다) */
/* ── ★§op-proc 굽기 — 블록이 부르는 proc 과 그 셸 (DESIGN-PROC §16 ①).  스텁 페이지에 `jit_build_procs` 뒤로 잇는다. ── */
_Static_assert(DSL_OPPROC_FAR_PM_BASE + DSL_PROC_FAR_PM_N <= JIT_OPPROC_N, "§op-proc: far_pm 구간이 vcpu 표를 넘는다");
_Static_assert(DSL_OPPROC_FAR_PM_BASE + DSL_PROC_FAR_PM_N <= DSL_OPPROC_SEG_PM_BASE
               && DSL_OPPROC_SEG_PM_BASE + DSL_PROC_SEG_PM_N <= JIT_OPPROC_N, "§op-proc: seg_pm 구간");
_Static_assert(VM_SEG_ATTR_DB == (1U << 10), "flow.dsl far_pm 의 속성 자리 이동 8 = D/B@10 (KVM 교환 형식)");
_Static_assert(TLB_N == 4096u, "flow.dsl FAR_TLB_MASK · segload.dsl SEG_TLB_MASK(4095) 가 TLB_N 과 다르다");
/* proc 셸 — 진입: RSI = 첫 인자 · EDI = k · R11 = proc · RSP ≡ 8 · 집 산 채 · R8~R10 = var.
 *   proc 은 `call r11` 로 RSP ≡ 0 에서 들어간다.  상태 0/1 → ret (RSI = 결과) · ≥2 → bail(k) (proc 이 폴트를 적었다). */
static void jit_emit_op_shell_body(jit_emit_t *e)
{
    UINT32 fail;
    je_store_d(e, JR_RDI, 4, JR_BASE, JIT_PK_DISP);
    je_store_d(e, JR_R8,  8, JR_BASE, JIT_PSAVE_DISP(0));
    je_store_d(e, JR_R9,  8, JR_BASE, JIT_PSAVE_DISP(1));
    je_store_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));
    je_call_reg(e, JR_R11);
    je_load_d(e, JR_R8,  8, JR_BASE, JIT_PSAVE_DISP(0));
    je_load_d(e, JR_R9,  8, JR_BASE, JIT_PSAVE_DISP(1));
    je_load_d(e, JR_R10, 8, JR_BASE, JIT_PSAVE_DISP(2));
    je_alu_ri(e, JALU_CMP, 4, JR_RDI, 2u);
    fail = je_jcc_fwd(e, 0x3);                                   /* jae fail (≥ 2) */
    je_u8(e, 0xC3);                                              /* ret → 부른 블록 (RSI = 결과) */
    je_patch_fwd(e, fail);
    je_add_rsp(e, 8u);                                           /* 부른 블록으로의 반환 주소 → 블록 수준 */
    je_load_d(e, JR_RSI, 4, JR_BASE, JIT_PK_DISP);               /* esi = k */
    je_exit_cyc_dyn(e);
    je_exit_to_c(e, TRUE);                                       /* 집 산 채 → ret */
}
static void jit_build_op_procs_(void);
static void jit_build_op_procs(void)                  /* §stub-a — A 판 호스트가 부르는 proc 은 BMI2 없이 */
{
    g_je_no_bmi2 = (UINT8)!g_mem_b; g_je_bmi2_bad = 0u;
    jit_build_op_procs_();
    g_je_no_bmi2 = 0u;
    if (g_je_bmi2_bad) jit_strict_die("§stub-a", "A 판 호스트의 고정 proc 이 BMI2 를 냈다 (이 호스트 밖에서는 #UD)");
}
static void jit_build_op_procs_(void)
{
    UINT32 cap = JIT_STUB_PAGES * 4096u, pos = g_jit_stub_pos;
    for (unsigned i = 0; i < DSL_PROC_FAR_PM_N; i++) {
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        int ok_ = g_dsl_proc_far_pm[i](&e);
        if (!ok_ || e.overflow) {
            serial_printf("[jit] §op-proc far_pm[%u]: ok=%d overflow=%u len=%u pos=%u cap=%u\n", (UINT64)i, (INT64)ok_, (UINT64)e.overflow, (UINT64)e.len, (UINT64)pos, (UINT64)cap);
            jit_strict_die("§op-proc far_pm", "굽기 실패 (페이지가 찼거나 emitter 거절)");
        }
        g_jit_op_proc[DSL_OPPROC_FAR_PM_BASE + i] = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u;
    }
    for (unsigned i = 0; i < DSL_PROC_SEG_PM_N; i++) {                    /* §desc-nocache */
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        int ok_ = g_dsl_proc_seg_pm[i](&e);
        if (!ok_ || e.overflow) jit_strict_die("§op-proc seg_pm", "굽기 실패 (페이지가 찼거나 emitter 거절)");
        g_jit_op_proc[DSL_OPPROC_SEG_PM_BASE + i] = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u;
    }
    for (unsigned s_ = 0; s_ < 6u; s_++) g_jit_seg_proc[s_] = g_jit_op_proc[DSL_OPPROC_SEG_PM_BASE + DSL_PROC_SEG_PM_IDX(s_, 1u)];
    for (unsigned i = 0; i < DSL_PROC_SEG_V86_N; i++) {                   /* §bigproc — V86 세그먼트 적재 */
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        int ok_ = g_dsl_proc_seg_v86[i](&e);
        if (!ok_ || e.overflow) jit_strict_die("§op-proc seg_v86", "굽기 실패 (페이지가 찼거나 emitter 거절)");
        g_jit_op_proc[DSL_OPPROC_SEG_V86_BASE + i] = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u;
    }
    for (unsigned s_ = 0; s_ < 6u; s_++) g_jit_seg_proc[6u + s_] = g_jit_op_proc[DSL_OPPROC_SEG_V86_BASE + DSL_PROC_SEG_V86_IDX(s_, 1u)];
    for (unsigned i = 0; i < 2u; i++) {                                     /* §spstub — SP 접기 (stub_emit_spc 와 같은 꼴 · 플래그 중립 · RSI 만 깬다) */
        jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        je_push_reg(&e, JR_RDI); je_push_reg(&e, JR_RCX);
        je_load_d(&e, JR_RCX, 4u, JR_BASE, (int)offsetof(jit_cpu_t, ss_ash));
        if (i == 0u) je_lea_bi(&e, 4u, JR_RDI, JR_R12, JR_RSI, 0);                                                          /* lea edi,[r12+rsi] */
        else           je_mov_rr_w(&e, 4u, JR_RDI, JR_RSI);                                                                   /* mov edi,esi */
        stub_emit_ssfold(&e);                                                                                                 /* lo = 폭으로 접기 · hi */
        je_lea_bi(&e, 4u, JR_R12, JR_RSI, JR_RDI, 0);                                                                         /* esp = hi + lo — ESP 집 */
        je_pop_reg(&e, JR_RCX); je_pop_reg(&e, JR_RDI); je_u8(&e, 0xC3);
        if (e.overflow) jit_strict_die("§spstub", "페이지가 찼다");
        g_jit_op_proc[i == 0u ? JIT_OPPROC_SPADD : JIT_OPPROC_SPSET] = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u;
    }
    {   jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
        jit_emit_op_shell_body(&e);
        if (e.overflow) jit_strict_die("§op-proc 셸", "페이지가 찼다");
        g_jit_op_shell = g_jit_stub_page + pos;
        pos = (pos + e.len + 15u) & ~15u; }
    g_jit_stub_pos = pos;
    {   unsigned i;                                                                /* §stkproc — 스택 proc 은 굽는 함수만 적는다 (지연) */
        for (i = 0; i < DSL_PROC_PUSHA_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_PUSHA_P_BASE + i] = g_dsl_proc_pusha_p[i];
        for (i = 0; i < DSL_PROC_POPA_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_POPA_P_BASE + i]  = g_dsl_proc_popa_p[i];
        for (i = 0; i < DSL_PROC_STOS_RUN_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_STOS_RUN_P_BASE + i] = g_dsl_proc_stos_run_p[i];   /* §opproc */
        for (i = 0; i < DSL_PROC_MOVS_RUN_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_MOVS_RUN_P_BASE + i] = g_dsl_proc_movs_run_p[i];
        for (i = 0; i < DSL_PROC_LODS_RUN_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_LODS_RUN_P_BASE + i] = g_dsl_proc_lods_run_p[i];
        for (i = 0; i < DSL_PROC_SCAS_RUN_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_SCAS_RUN_P_BASE + i] = g_dsl_proc_scas_run_p[i];
        for (i = 0; i < DSL_PROC_CMPS_RUN_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_CMPS_RUN_P_BASE + i] = g_dsl_proc_cmps_run_p[i];
        for (i = 0; i < DSL_PROC_STOS_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_STOS_P_BASE + i] = g_dsl_proc_stos_p[i];
        for (i = 0; i < DSL_PROC_LODS_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_LODS_P_BASE + i] = g_dsl_proc_lods_p[i];
        for (i = 0; i < DSL_PROC_SCAS_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_SCAS_P_BASE + i] = g_dsl_proc_scas_p[i];
        for (i = 0; i < DSL_PROC_MOVS_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_MOVS_P_BASE + i] = g_dsl_proc_movs_p[i];
        for (i = 0; i < DSL_PROC_CMPS_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_CMPS_P_BASE + i] = g_dsl_proc_cmps_p[i];
        for (i = 0; i < DSL_PROC_LES_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_LES_P_BASE + i]  = g_dsl_proc_les_p[i];
        for (i = 0; i < DSL_PROC_FLOW_INT_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_FLOW_INT_P_BASE + i]  = g_dsl_proc_flow_int_p[i];
        for (i = 0; i < DSL_PROC_FLOW_IRET_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_FLOW_IRET_P_BASE + i] = g_dsl_proc_flow_iret_p[i];
        for (i = 0; i < DSL_PROC_POP_SREG_B_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_POP_SREG_B_P_BASE + i] = g_dsl_proc_pop_sreg_b_p[i];
        for (i = 0; i < DSL_PROC_CALLF_RM_P_N; i++)   g_jit_op_proc_bake[DSL_OPPROC_CALLF_RM_P_BASE + i]   = g_dsl_proc_callf_rm_p[i];
        for (i = 0; i < DSL_PROC_RETF_RM_P_N; i++)    g_jit_op_proc_bake[DSL_OPPROC_RETF_RM_P_BASE + i]    = g_dsl_proc_retf_rm_p[i];
        for (i = 0; i < DSL_PROC_IRET_RM_P_N; i++)    g_jit_op_proc_bake[DSL_OPPROC_IRET_RM_P_BASE + i]    = g_dsl_proc_iret_rm_p[i];
        for (i = 0; i < DSL_PROC_RETFI_RM_P_N; i++)   g_jit_op_proc_bake[DSL_OPPROC_RETFI_RM_P_BASE + i]   = g_dsl_proc_retfi_rm_p[i];
        for (i = 0; i < DSL_PROC_RETF_PM_P_N; i++)    g_jit_op_proc_bake[DSL_OPPROC_RETF_PM_P_BASE + i]    = g_dsl_proc_retf_pm_p[i];
        for (i = 0; i < DSL_PROC_CALLF_PM_P_N; i++)   g_jit_op_proc_bake[DSL_OPPROC_CALLF_PM_P_BASE + i]   = g_dsl_proc_callf_pm_p[i];
        for (i = 0; i < DSL_PROC_JMPF_RM_P_N; i++)    g_jit_op_proc_bake[DSL_OPPROC_JMPF_RM_P_BASE + i]    = g_dsl_proc_jmpf_rm_p[i];
        for (i = 0; i < DSL_PROC_JMPF_PM_P_N; i++)    g_jit_op_proc_bake[DSL_OPPROC_JMPF_PM_P_BASE + i]    = g_dsl_proc_jmpf_pm_p[i];
        for (i = 0; i < DSL_PROC_UNARYM_P_N; i++)     g_jit_op_proc_bake[DSL_OPPROC_UNARYM_P_BASE + i]     = g_dsl_proc_unarym_p[i];
        for (i = 0; i < DSL_PROC_ALU2M_P_N; i++)      g_jit_op_proc_bake[DSL_OPPROC_ALU2M_P_BASE + i]      = g_dsl_proc_alu2m_p[i];
        for (i = 0; i < DSL_PROC_ALU2MR_P_N; i++)     g_jit_op_proc_bake[DSL_OPPROC_ALU2MR_P_BASE + i]     = g_dsl_proc_alu2mr_p[i];
        for (i = 0; i < DSL_PROC_PUSHF_P_N; i++)      g_jit_op_proc_bake[DSL_OPPROC_PUSHF_P_BASE + i]      = g_dsl_proc_pushf_p[i];   /* §bigproc */
        for (i = 0; i < DSL_PROC_POPF_P_N; i++)       g_jit_op_proc_bake[DSL_OPPROC_POPF_P_BASE + i]       = g_dsl_proc_popf_p[i];
        for (i = 0; i < DSL_PROC_CLI_P_N; i++)        g_jit_op_proc_bake[DSL_OPPROC_CLI_P_BASE + i]        = g_dsl_proc_cli_p[i];
        for (i = 0; i < DSL_PROC_STI_P_N; i++)        g_jit_op_proc_bake[DSL_OPPROC_STI_P_BASE + i]        = g_dsl_proc_sti_p[i];
        for (i = 0; i < DSL_PROC_LDS_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_LDS_P_BASE + i]  = g_dsl_proc_lds_p[i];
        for (i = 0; i < DSL_PROC_LFS_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_LFS_P_BASE + i]  = g_dsl_proc_lfs_p[i];   /* §bigproc */
        for (i = 0; i < DSL_PROC_LGS_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_LGS_P_BASE + i]  = g_dsl_proc_lgs_p[i];
        for (i = 0; i < DSL_PROC_LSS_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_LSS_P_BASE + i]  = g_dsl_proc_lss_p[i];
        for (i = 0; i < DSL_PROC_BCD_AA_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_BCD_AA_P_BASE + i]  = g_dsl_proc_bcd_aa_p[i];   /* §bigproc */
        for (i = 0; i < DSL_PROC_BCD_DA_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_BCD_DA_P_BASE + i]  = g_dsl_proc_bcd_da_p[i];
        for (i = 0; i < DSL_PROC_BCD_AAD_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_BCD_AAD_P_BASE + i] = g_dsl_proc_bcd_aad_p[i];
        for (i = 0; i < DSL_PROC_BCD_AAM_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_BCD_AAM_P_BASE + i] = g_dsl_proc_bcd_aam_p[i];
        for (i = 0; i < DSL_PROC_DIV1V_P_N; i++)   g_jit_op_proc_bake[DSL_OPPROC_DIV1V_P_BASE + i]   = g_dsl_proc_div1v_p[i];   /* §bigproc */
        for (i = 0; i < DSL_PROC_DIV1BV_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_DIV1BV_P_BASE + i]  = g_dsl_proc_div1bv_p[i];
        for (i = 0; i < DSL_PROC_SYSDESC_SQV_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_SYSDESC_SQV_P_BASE + i] = g_dsl_proc_sysdesc_sqv_p[i];
        for (i = 0; i < DSL_PROC_INS_RUN_P_N; i++)  g_jit_op_proc_bake[DSL_OPPROC_INS_RUN_P_BASE + i]  = g_dsl_proc_ins_run_p[i];
        for (i = 0; i < DSL_PROC_OUTS_RUN_P_N; i++) g_jit_op_proc_bake[DSL_OPPROC_OUTS_RUN_P_BASE + i] = g_dsl_proc_outs_run_p[i];
    }
}
/* ══ §stkproc — 스택 proc 의 지연 굽기 (DESIGN-STUB2 §3.5) ══════════════════════════════════════════════════════════════════
 *   proc 안의 스택 접근 = 손 스택 레시피(`jit_emit_stk_acc`)의 «인라인» 판 — 굽는 동안(`g_pbake_on`) 스텁 판은 안 나가고,
 *   k 는 런타임 표지(`JIT_K_RT`)라 느린 팔이 vcpu `pk` 칸에서 읽는다.  레시피가 블록 모드 워드로 꼬리를 고르므로 proc 도
 *   모드 워드마다 굽는다 — 처음 필요할 때 (방출 자리).  두 벌: 창 판(창 꼬리) · 비창 판(소프트 TLB 꼬리).  창 판 안에서
 *   우리 사정 폴트면 처리기가 부른 블록 자리를 비창 판으로 바꿔 낀다 (`jit_stkproc_win_fault`) — proc 은 고치지 않는다.
 *   착지는 블록과 같이 접근의 DONE 자리에서 곧장 낸다.  rel8 이 안 닿으면 그 접근만 뒤집지 않은 꼬리로 다시 낸다.  번역 중인 명령의
 *   착지 칸은 굽기 동안 따로 둔다. */
/* 굽기 캐시 — (proc 색인, 모드 워드) → 두 벌.  ★성긴 표 (열린 주소 · 선형 탐사): 색인 × 모드 256 의 빽빽한 표는 색인이 수천이면
 *   MB 단위인데, 실제로 굽는 것은 쓰인 (색인, 모드) 뿐이다. */
typedef struct { UINT32 key; UINT8 bad, term, tstore; UINT8 *win, *nw; } jit_spc_ent_t;   /* key = 색인·256 + 모드 + 1 (0 = 빈 칸) · term/tstore = §term-smc */
#define JIT_SPC_N 16384u
static jit_spc_ent_t g_jit_spc[JIT_SPC_N];
static unsigned      g_jit_spc_used;
static jit_spc_ent_t *jit_spc_slot(unsigned ix, UINT8 mode, BOOLEAN add)
{
    const UINT32 key = ix * 256u + mode + 1u;
    unsigned h = (key * 2654435761u) >> 18;                            /* 상위 14 비트 */
    for (;; h = (h + 1u) & (JIT_SPC_N - 1u)) {
        jit_spc_ent_t *t = &g_jit_spc[h];
        if (t->key == key) return t;
        if (!t->key) {
            if (!add || g_jit_spc_used >= JIT_SPC_N * 3u / 4u) return (jit_spc_ent_t *)0;
            g_jit_spc_used++; t->key = key; return t; }
    }
}
static UINT32       g_stub_proc_pos;
static const char  *g_pbake_why;
/* ★§term-smc — 종결자 명령이 부르는 proc 판: 블록 안 종결자처럼 쓰기를 전부 DEFER 로 굽는다 (`c->term`).  쓰기가 자기 블록을 덮어도
 *   proc 이 끝까지 돌고 셸이 결과를 커밋한다 — 즉시판이면 첫 쓰기에서 k+1 로 떠나 나머지(둘째 밀기 · CS 적재 · IP)를 잃는다.
 *   쓰기를 냈으면(`tstore`) 놓는 셸이 블록 꼬리의 표지 지우기를 청구한다 (`g_xs.term_store`). */
static BOOLEAN      g_pbake_term, g_pbake_tstore;
static int jit_proc_stk(jit_emit_t *e, UINT8 recipe, UINT8 w, UINT8 hr)
{
    const UINT32 at = e->len;
    if (!g_pbake_on) { g_pbake_why = "굽기 문맥 밖"; return 0; }
    for (unsigned t = 0; t < 2u; t++) {
        g_land_n = 0; g_land_fail = FALSE; g_land_far = (BOOLEAN)(t != 0u);
        /* 플래그 «산» 판 (fl=1) — `flagsafe` proc 은 게스트 플래그를 호스트에 둔 채 불린다: 인라인 꼬리가 깨는 자리를 괄호로 감싼다 */
        if (jit_emit_stk_acc(e, recipe, w, recipe == 4u ? hr : JLINK_NO_HR, recipe == 3u ? hr : JLINK_NO_HR, JIT_K_RT, 1u, g_pbake_term)
                && !g_land_fail && jpr_land_flush(e) && !e->overflow) {
            g_land_n = 0; g_land_far = FALSE;
            if (recipe == 4u && g_pbake_term) g_pbake_tstore = TRUE;
            return 1;
        }
        e->len = at; e->overflow = 0u;                                   /* 되감고 뒤집지 않은 꼬리로 한 번 더 */
    }
    g_land_n = 0; g_land_far = FALSE;
    g_pbake_why = g_jlink_place_why ? g_jlink_place_why : "스택 레시피 거절";
    return 0;
}
/* §opproc — 자리 레인 proc 의 접근 구멍: 굽는 자리에서 곧장 푼다 — k 는 표지 · 인라인 레시피 ·
 *   착지는 접근마다 그 자리 (rel8 이 안 닿으면 그 접근만 뒤집지 않은 꼬리로).  재료·세그먼트는 굽은 상수(`strp`)다 — 인수 풀이 없다. */
static int jit_proc_acc(jit_emit_t *e, UINT8 recipe, const jlink_acc_t *a0, UINT32 seg)
{
    const UINT32 at = e->len;
    jlink_acc_t a1 = *a0;
    const jlink_acc_t *a = &a1;
    if (!g_pbake_on) { g_pbake_why = "굽기 문맥 밖"; return 0; }
    if (seg != 0xFFu && (recipe == 7u || recipe == 8u)) {        /* 세그먼트 = 굽기 열쇠 — 못박힌 폼(ES)은 0xFF */
        if (seg > 5u) { g_pbake_why = "세그먼트 열쇠가 범위 밖"; return 0; }
        if (JLINK_STR_SLOT(a1.strp) == 6u)                          /* SI 자리만 덮이는 세그먼트 — DI 자리는 ES 로 못박혀 있다 */
            a1.strp = (UINT8)((a1.strp & (UINT8)~0x70u) | (UINT8)(seg << 4));
        a1.seg_off = (UINT8)JLINK_OFF_NONE;
    }
    if (recipe == 6u) g_pbake_spundo = TRUE;
    if (recipe == 3u || recipe == 4u)                              /* 스택 — 스택 proc 과 같은 인라인 레시피 (표지 k · 플래그 산 판) */
        return jit_proc_stk(e, recipe, a->w, recipe == 3u ? a->hr : a->from_hr);
    for (unsigned t = 0; t < 2u; t++) {
        jit_acc_ctx_t c; __builtin_memset(&c, 0, sizeof c);
        c.k = JIT_K_RT; c.live = a->fl_at; c.term = (UINT8)g_pbake_term;
        g_land_n = 0; g_land_fail = FALSE; g_land_far = (BOOLEAN)(t != 0u);
        if (jit_link_access(e, &c, recipe, a) && !g_land_fail && jpr_land_flush(e) && !e->overflow) {
            g_land_n = 0; g_land_far = FALSE;
            if (c.term_store) g_pbake_tstore = TRUE;
            return 1;
        }
        e->len = at; e->overflow = 0u;
    }
    g_land_n = 0; g_land_far = FALSE;
    g_pbake_why = g_jlink_place_why ? g_jlink_place_why : "접근 레시피 거절";
    return 0;
}
/* §opproc — §sp-undo 기록(k = 표지)을 낸 proc 판의 «성공» 끝: 기록을 지운다 (명령이 끝났다 — 블록의 번역기가 하던 일).
 *   proc 안 bail 이면 여기 안 오고 기록이 남는다 → C 가 bail 의 k 를 고칠 때 기록의 k 도 같이 고친다 (`jit_bail_k_fix`). */
static void jit_proc_spundo_end(jit_emit_t *e)
{
    if (!g_pbake_spundo) return;
    je_movabs(e, JR_RDI, (UINT64)(UINTN)&g_jit_sp_undo);
    je_store_imm_d(e, 1u, JR_RDI, (int)__builtin_offsetof(jit_sp_undo_t, valid), 0u);
}
/* §opproc — proc 판 안의 proc 호출: 기동 때 구운 proc(`far_pm` 류 — 굽는 함수가 없다)만 — `call rel32` 를 굽는 자리에서 푼다. */
static int jit_proc_call_static(jit_emit_t *e, UINT32 ix)
{
    UINT8 *to;
    INT64 rel;
    if (!g_pbake_on || ix >= JIT_OPPROC_N || g_jit_op_proc_bake[ix] || !(to = g_jit_op_proc[ix])) {
        g_pbake_why = "proc 안 proc 호출: 기동 때 구운 proc 이 아니다"; return 0; }
    rel = (INT64)(UINTN)to - (INT64)(UINTN)(e->buf + e->len + 5u);
    if (rel != (INT64)(INT32)rel) { g_pbake_why = "proc 안 proc 호출: rel32 밖"; return 0; }
    je_u8(e, 0xE8); je_u32(e, (UINT32)(INT32)rel);
    return !e->overflow;
}
/* §opproc — 재료(§mat-hole)가 뒤따르는 접근 구멍: 구멍을 미뤄 두고, 재료 바이트를 낸 뒤 떼어(되감고) 그 자리에 구멍을 낸다.
 *   메모리 자리(레시피 0)는 «셸이 넘긴 오프셋(R10) + 세그 열쇠» 로 선다 — base·index 없음, 덧셈 레지스터 = R10, 주소 크기는
 *   셸이 이미 접었다 (32).  재료의 창 꼴 사실(`wfa`·`wfl`)은 굽기와 같은 m0 기록기로 받는다. */
static jlink_acc_t g_pacc;
static UINT8       g_pacc_recipe, g_pacc_wa, g_pacc_wl;
static UINT32      g_pacc_seg, g_pacc_mat0;
static BOOLEAN     g_pacc_on;
static void jit_proc_acc_defer(const jlink_acc_t *a, UINT8 recipe, UINT32 seg)
{
    g_pacc = *a; g_pacc_recipe = recipe; g_pacc_seg = seg; g_pacc_on = TRUE;
}
static void jit_proc_mat_begin(jit_emit_t *e)
{
    g_pacc_mat0 = e->len; g_pacc_wa = 0u; g_pacc_wl = 0u;
    e->wfa_slot = &g_pacc_wa; e->wfl_slot = &g_pacc_wl; e->wfa_at = e->len;
}
static int jit_proc_mat_end(jit_emit_t *e, UINT8 fl_mat)
{
    jlink_material_t m; jea_t J;
    const UINT32 n = e->len - g_pacc_mat0;
    e->wfa_slot = (UINT8 *)0; e->wfl_slot = (UINT8 *)0;
    if (!g_pbake_on || !g_pacc_on || g_pacc_recipe != 0u || n == 0u || n > JLINK_MAT_MAX || g_pacc_seg > 5u) {
        g_pbake_why = "재료: 미룬 구멍이 없거나 메모리 자리가 아니다"; return 0; }
    g_pacc_on = FALSE;
    if (fl_mat & 1u) g_pacc_wl |= 0x40u;                             /* JE_WFL_FLLIVE — 재료가 게스트 플래그를 냈다 */
    jmat_bytes_proc(&m, e->buf + g_pacc_mat0, (UINT8)n);            /* proc 몸 (dslc 산출물) 이 낸 바이트 — 바이트 재료의 입구 */
    e->len = g_pacc_mat0;                                            /* 재료는 구멍이 낸다 (빠른 길 · 착지 사본) */
    __builtin_memset(&J, 0, sizeof J);
    J.seg = (UINT8)g_pacc_seg; J.base = 0xFFu; J.index = 0xFFu; J.base_w = 4u; J.index_w = 0u; J.shift = 0u; J.disp = 0;
    J.a32 = 1u; J.w = g_pacc.w; J.add = JR_R10;
    {   const UINT32 at = e->len;
        const unsigned isl0_ = g_land_n;                                 /* ④ — 앞 접근이 미룬 착지 */
        for (unsigned t = 0; t < 2u; t++) {
            UINT8 fl = g_pacc.fl_at;
            BOOLEAN ok;
            g_land_n = isl0_; g_land_fail = FALSE; g_land_far = (BOOLEAN)(t != 0u); g_pmat.on = FALSE;
            if (g_pacc.memf & (JIT_MEMF_STORE | JIT_MEMF_RMW))
                ok = jpr_write_mat(e, &J, JIT_K_RT, &fl, g_pacc.memf, &m, g_pacc_wa, g_pacc_wl, g_pacc.defer, FALSE);
            else
                ok = jpr_read_mat(e, &J, JIT_K_RT, &fl, g_pacc.memf, &m, g_pacc_wa, g_pacc_wl);
            if (ok && !g_land_fail && jit_proc_land_settle(e, isl0_) && !e->overflow) { g_land_far = FALSE; return 1; }
            e->len = at; e->overflow = 0u;
        }
        g_land_n = isl0_; g_land_far = FALSE;
        g_pbake_why = g_jlink_place_why ? g_jlink_place_why : "메모리 재료 레시피 거절";
        return 0; }
}
/* ④ — 접근이 남긴 착지: plan 레인 창 판이고 전부 창 꼴이면 proc 끝으로 미룬다 (빠른 길에 `jmp 너머` 가 없다).  아니면 그 자리에서. */
static BOOLEAN jit_proc_land_settle(jit_emit_t *e, unsigned isl0)
{
    unsigned q;
    BOOLEAN all_win = TRUE;
    for (q = isl0; q < g_land_n; q++) if (!g_land[q].win) { all_win = FALSE; break; }
    if (g_pbake_land_defer && all_win) return TRUE;
    if (g_land_n) g_pbake_land_inline = TRUE;
    if (!jpr_land_flush(e)) return FALSE;
    g_land_n = 0;
    return TRUE;
}
/* §opproc — 갈라 둔 창 쓰기의 느린 몫 (착지 팔 · 재료 사본 · 커밋) — `jit_emit_res_write_mat` 의 뒷부분 그대로 */
static BOOLEAN jit_proc_mat_slow(jit_emit_t *e, UINT8 *fl)
{
    UINT8 fl2 = g_pmat.fl2;
    BOOLEAN r;
    g_pmat.split = TRUE;
    g_pbake_ea_rsi = FALSE;                                         /* 느린 몫은 RSI 가 바뀐 뒤다 — 주소는 덧셈 레지스터(R10)에서 */
    e->ro_mat = (const void *)&g_pmat.m; e->ro_reload = (UINT8)g_pmat.reload; e->ro_njoin = 0u;
    r = jpr_mid(e, &g_pmat.J, g_pmat.k, g_pmat.memf);
    e->ro_mat = (const void *)0;
    if (r) {
        if (g_pmat.reload) je_load_d(e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);
        (void)jlink_mat_put(e, &g_pmat.m, FALSE);
        r = jpr_end(e, &g_pmat.J, g_pmat.k, &fl2, g_pmat.defer, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES | (g_pmat.memf & JIT_MEMF_NOVAR)));
    }
    g_pmat.split = FALSE; g_pmat.on = FALSE;
    if (!r) { g_pbake_why = g_jlink_place_why ? g_jlink_place_why : "proc 끝: 쓰기의 느린 몫"; return FALSE; }
    if (!g_win_cnt_off) g_mat_hole_n[2]++;
    *fl = fl2;
    return !e->overflow;
}
/* plan 레인 proc 판 머리 — 빠른 길 EA 머리 없음 (② — RSI 가 이미 EA) · 창 판이면 착지·느린 몫을 끝으로 (④) */
static void jit_proc_plan_head(void) { g_pbake_ea_rsi = TRUE; g_pbake_land_defer = g_win_xl; }
static void jit_proc_tail(jit_emit_t *e, UINT8 fl)
{
    jit_proc_spundo_end(e);
    if (!fl) { je_mov_rr64(e, JR_R11, JR_RSI); je_load_flags(e, JIT_RFLAGS_DISP); je_mov_rr64(e, JR_RSI, JR_R11); }   /* 산 플래그로 나간다 */
    je_u8(e, 0x48); je_u8(e, 0x8D); je_u8(e, 0x64); je_u8(e, 0x24); je_u8(e, 0x08);   /* lea rsp,[rsp+8] */
    je_u8(e, 0xC3);
}
static int jit_proc_smc(jit_emit_t *e, UINT8 fl)
{
    jlink_acc_t a_; __builtin_memset(&a_, 0, sizeof a_);
    a_.hr = 0u; a_.from_hr = JLINK_NO_HR; a_.to_hr = JLINK_NO_HR; a_.fl_at = fl;
    return jit_proc_acc(e, 2u, &a_, 0xFFu);
}
/* proc 판의 끝.  ⑥ — 창 쓰기가 코드 페이지를 치면 반드시 폴트(착지)로 간다 (§smc-guard: 코드 페이지는 창 쓰기 보호) —
 *   그러니 착지를 미뤘으면 SMC 지연 bail 은 «착지 뒤» 에만: 빠른 길 = 꼬리, 착지는 끝나고 [SMC 검사 → 꼬리] 로 돌아온다.
 *   착지를 그 자리에서 냈으면 (비창 판 · 섞인 판) 종전대로 빠른 길에 검사.  ★미룬 착지의 귀환점 바꾸기는 «접근이 몸의 마지막
 *   일» 인 plan 레인 proc 에서만 옳다 (`jit_proc_plan_head` 가 켠다). */
static int jit_proc_end(jit_emit_t *e, UINT8 fl, BOOLEAN smc)
{
    const BOOLEAN defer = (BOOLEAN)((g_land_n || g_pmat.on) && !g_pbake_land_inline);
    UINT32 ls, over;
    unsigned q;
    if (smc && !defer && !jit_proc_smc(e, fl)) return 0;
    ls = e->len;
    jit_proc_tail(e, fl);
    if (g_pmat.on) {                                                /* 창 쓰기의 느린 몫 → [SMC 검사] → 꼬리 (빠른 길엔 둘 다 없다) */
        UINT8 fs_ = fl;
        if (g_land_n) { g_pbake_why = "proc 끝: 미룬 착지와 쓰기 느린 몫이 같이 — 안 받는다"; return 0; }
        if (!jit_proc_mat_slow(e, &fs_)) return 0;
        if (smc && !jit_proc_smc(e, fs_)) return 0;
        jit_proc_tail(e, fs_);
        return !e->overflow;
    }
    if (!g_land_n) return !e->overflow;
    if (!defer) { g_pbake_why = "proc 끝: 못 낸 착지"; return 0; }
    if (smc) {                                                      /* 미룬 착지는 잠깐 비켜 둔다 — SMC 검사 레시피가 착지 칸을 쓴다 */
        static jit_land_t keep_[JIT_LAND_MAX];
        const unsigned nk_ = g_land_n;
        int ok_;
        __builtin_memcpy(keep_, g_land, sizeof g_land); g_land_n = 0;
        ls = e->len; ok_ = jit_proc_smc(e, fl);
        if (ok_ && g_land_n) { g_pbake_why = "proc 끝: SMC 검사가 착지를 남겼다"; ok_ = 0; }
        __builtin_memcpy(g_land, keep_, sizeof g_land); g_land_n = nk_;
        if (!ok_) return 0;
        jit_proc_tail(e, fl); }
    for (q = 0; q < g_land_n; q++) g_land[q].done = ls;
    g_land_no_over = TRUE;                                           /* ret 뒤 — `jmp 너머` 없음 */
    over = jpr_land_flush(e);
    g_land_no_over = FALSE;
    if (!over) { g_pbake_why = "proc 끝: 착지"; return 0; }
    g_land_n = 0;
    return !e->overflow;
}
/* §stkproc — proc 안 `spadd(w)`: SP += w (SS.D 로 접는다 · 플래그 무관 — 스택 스텁의 SP 커밋과 같은 시퀀스).  RSI·RDI 를 깬다. */
static int jit_proc_spadd(jit_emit_t *e, UINT8 w)
{
    if (!g_pbake_on || (w != 2u && w != 4u)) { g_pbake_why = "spadd: 굽기 문맥 밖 · 폭"; return 0; }
    stub_emit_spc(e, ST_RD, w == 2u ? 1u : 2u);
    return !e->overflow;
}
static int jit_stkproc_bake1(unsigned ix, UINT8 mode, unsigned nw)              /* → g_stub_proc 첨자 (−1 = 실패) */
{
    if (!g_jit_proc_area) {
        UINT8 *at = g_jit_arena_va + g_jit_arena_cap + (2u << 20) + g_jit_ring_bytes;
        void *r = mmap(at, JIT_PROC_AREA, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (r != (void *)at) { serial_printf("[jit] §stkproc: proc 영역을 못 붙였다\n"); return -1; }
        g_jit_proc_area = at;
        serial_printf("[jit] 코드 지도: proc 영역 %p (+%x)\n", at, (UINT64)JIT_PROC_AREA);
    }
    if (g_stub_proc_pos + 4096u > JIT_PROC_AREA) { jit_strict_die("§stkproc", "proc 영역이 찼다 — JIT_PROC_AREA 가 작다"); return -1; }
    UINT8 *const buf = g_jit_proc_area + g_stub_proc_pos;
    const UINT32 cap = JIT_PROC_AREA - g_stub_proc_pos;
    jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
    e.buf = buf; e.cap = cap; e.homes_live = 1u;
    {   const UINT8 mode0 = g_xlate_mode; const char *why0 = g_jlink_place_why;
        const BOOLEAN iso0 = g_land_far, wxl0 = g_win_xl, isf0 = g_land_fail;
        const unsigned isn0 = g_land_n;
        static jit_land_t isl0[JIT_LAND_MAX];
        int ok;
        __builtin_memcpy(isl0, g_land, sizeof g_land);                     /* 번역 중인 명령의 착지 칸 — 굽기가 접근마다 쓴다 */
        /* ★번역 중인 명령·블록의 상태가 굽기에 새지 않게 — 모드 워드만으로 (지연 굽기는 번역 «도중» 이다) */
        UINT32 (*const cyc0)(UINT32, BOOLEAN) = g_je_exit_cyc;
        const BOOLEAN spu0 = g_xs.spundo;                             /* 레시피 6 이 번역기 표지를 세운다 — 번역 중인 명령에 새면 안 된다 */
        g_xlate_mode = mode; g_pbake_on = TRUE; g_pbake_why = (const char *)0; g_je_exit_rsp_disp = JIT_EXIT_RSP_DISP;
        g_pbake_spundo = FALSE;
        g_pbake_ea_rsi = FALSE; g_pbake_land_defer = FALSE; g_pbake_land_inline = FALSE; g_pmat.on = FALSE; g_pmat.split = FALSE;
        g_je_exit_cyc = 0;                                               /* 표지 k 의 출구 사이클은 C 가 진짜 k 로 청구한다 (§prc-k) */
        g_land_far = FALSE; g_land_n = 0;
        g_win_xl = (BOOLEAN)(!nw && g_win_on && (!(mode & JIT_MODE_PG) || g_win_pg_on));
        ok = g_jit_op_proc_bake[ix](&e);
        g_xlate_mode = mode0; g_pbake_on = FALSE; g_je_exit_rsp_disp = 0; g_je_exit_cyc = cyc0;
        g_land_far = iso0; g_win_xl = wxl0; g_jlink_place_why = why0; g_xs.spundo = spu0;
        __builtin_memcpy(g_land, isl0, sizeof g_land); g_land_n = isn0; g_land_fail = isf0;
        if (!ok || e.overflow || e.len > 0xFFFFu) {
            serial_printf("[jit] §stkproc: 굽기 실패 — proc %u · 모드 %x · %a · %a\n", (UINT64)ix, (UINT64)mode, (UINT64)(UINTN)(nw ? "비창" : "창"),
                          (UINT64)(UINTN)(g_pbake_why ? g_pbake_why : (e.overflow ? "칸을 넘었다" : "생성물 거절")));
            return -1; } }
    if (g_stub_nproc >= STUB2_NPROC_MAX) { jit_strict_die("§stkproc", "proc 표가 찼다 — STUB2_NPROC_MAX 가 작다"); return -1; }
    {   stub2_proc_t *pr = &g_stub_proc[g_stub_nproc];
        pr->lo = buf; pr->hi = buf + e.len; pr->win = pr->nw = (UINT8 *)0;
        {   const char *pmv = getenv("JIT_PERFMAP");   /* §perfmap — proc 도 */
            if (pmv && *pmv == '1') { char fn_[64]; snprintf(fn_, sizeof fn_, "/tmp/perf-%d.map", (int)getpid());
                FILE *pm = fopen(fn_, "a"); if (pm) { fprintf(pm, "%lx %x proc_%u_m%02x_w%u\n", (unsigned long)(UINTN)buf, (unsigned)e.len, ix, (unsigned)mode, nw); fclose(pm); } } }
        g_stub_proc_pos = (g_stub_proc_pos + e.len + 15u) & ~15u;
        return (int)g_stub_nproc++; }
}
/* 크래시 덤프 — rip 이 구운 proc 안이면 (색인 · 모드 · 창/비창) 과 proc 전체 바이트를 찍는다.  찾았으면 1. */
static int jit_crash_dump_proc(const UINT8 *ip)
{
    unsigned i, q;
    for (i = 0; i < g_stub_nproc; i++) {
        const stub2_proc_t *pr = &g_stub_proc[i];
        if (!pr->lo || ip < pr->lo || ip >= pr->hi) continue;
        unsigned ix = ~0u, mode = 0u; const char *v = "?";
        for (q = 0; q < JIT_SPC_N; q++) {
            const jit_spc_ent_t *t = &g_jit_spc[q];
            if (!t->key || (t->win != pr->lo && t->nw != pr->lo)) continue;
            ix = (t->key - 1u) / 256u; mode = (t->key - 1u) % 256u; v = (t->win == pr->lo) ? "창" : "비창";
            break;
        }
        serial_printf("[CRASH] §stkproc proc #%u (색인 %u · 모드 %02x · %a) len=%u rip@+%u\n", (UINT64)i, (UINT64)ix, (UINT64)mode,
                      (UINT64)(UINTN)v, (UINT64)(pr->hi - pr->lo), (UINT64)(ip - pr->lo));
        serial_printf("[CRASH] proc bytes:");
        for (q = 0; q < (unsigned)(pr->hi - pr->lo); q++) serial_printf("%a%02x", (UINT64)(UINTN)((q % 32u == 0u) ? "\n  " : " "), (UINT64)pr->lo[q]);
        serial_printf("\n");
        return 1;
    }
    /* 고정 proc 페이지 (`g_jit_stub_page` — far_pm · seg_pm · seg_v86 · SPADD/SPSET · 겹 스텁 …): 오프셋과 머리가 가장 가까운 앞 proc */
    if (g_jit_stub_page && ip >= g_jit_stub_page && ip < g_jit_stub_page + JIT_STUB_PAGES * 4096u) {
        unsigned best = ~0u; const UINT8 *bp = (const UINT8 *)0;
        for (q = 0; q < JIT_OPPROC_N; q++)
            if (g_jit_op_proc[q] && g_jit_op_proc[q] <= ip && (!bp || g_jit_op_proc[q] > bp)) { bp = g_jit_op_proc[q]; best = q; }
        serial_printf("[CRASH] rip = 고정 proc 페이지 +%x · 앞의 proc 색인 %u (+%x)\n", (UINT64)(ip - g_jit_stub_page),
                      (UINT64)best, (UINT64)(bp ? ip - bp : 0u));
        for (q = 0; q < 12u; q++)
            if (g_jit_seg_proc[q] && g_jit_seg_proc[q] == bp) serial_printf("[CRASH]   = seg_proc[%u] (%a · 세그먼트 %u)\n", (UINT64)q,
                                                                           (UINT64)(UINTN)(q < 6u ? "seg_pm" : "seg_v86"), (UINT64)(q % 6u));
        if (bp) {
            serial_printf("[CRASH] proc 머리부터 rip+16 까지:");
            for (const UINT8 *x = bp; x < ip + 16 && x < bp + 4096; x++) serial_printf("%a%02x", (UINT64)(UINTN)(((x - bp) % 32 == 0) ? "\n  " : " "), (UINT64)*x);
            serial_printf("\n");
        }
        return 1;
    }
    return 0;
}
static UINT8 jit_xlate_mode_now(void) { return g_xlate_mode; }
static UINT8 *jit_stkproc_target(unsigned ix, UINT8 mode)
{
    UINT8 *w = jit_stkproc_get(ix, mode);
    if (!w || !g_jit_op_proc_bake[ix] || g_win_xl) return w;          /* 굽기 proc 이 아니면(far_pm·seg_pm) 그대로 */
    return jit_spc_slot(ix, mode, FALSE)->nw;                          /* get 이 성공했으니 칸이 있다 */
}
/* ★§opproc — proc 은 «굽는 순간» 의 노브를 박는다 (기동에 정해지는 노브는 축이 필요 없다).  실행 중에 바뀌면서 낼 코드를
 *   바꾸는 것(§store-native · §load-native — 디버그 기록기 무장)은 바뀔 때 여기로: 캐시를 비우면 다음 방출이 새로 굽는다.
 *   이미 구운 proc 은 그대로 둔다 — 그걸 부르는 블록은 같은 자리에서 비워졌다 (`jit_flush_all`). */
static void jit_stkproc_invalidate(void)
{
    __builtin_memset(g_jit_spc, 0, sizeof g_jit_spc);
    g_jit_spc_used = 0u;
}
/* `term` = 종결자 명령이 부르는 proc 판 (§term-smc · 1/0) — 한 색인은 늘 같은 종류의 셸이 부른다; 어긋나면 굽기 전제가 깨진 것이다.
 *   −1 = 묻지 않는다 (구운 판을 찾기만 하는 재배치 · 종결자가 아닌 방출 자리는 0 으로 굽는다).
 *   `tstore` ← 그 proc 판이 DEFER 쓰기를 냈나 (놓는 셸이 블록 꼬리의 표지 지우기를 청구한다). */
static UINT8 *jit_stkproc_get_t(unsigned ix, UINT8 mode, int term, BOOLEAN *tstore)
{
    if (tstore) *tstore = FALSE;
    if (ix >= JIT_OPPROC_N) return (UINT8 *)0;
    if (!g_jit_op_proc_bake[ix]) return g_jit_op_proc[ix];
    if (!jit_stub_on()) return (UINT8 *)0;
    jit_spc_ent_t *c = jit_spc_slot(ix, mode, TRUE);
    if (!c) { jit_strict_die("§stkproc", "굽기 캐시가 찼다 — JIT_SPC_N 이 작다"); return (UINT8 *)0; }
    if (c->win || c->bad) {
        if (term >= 0 && c->term != (UINT8)term) jit_strict_die("§term-smc", "한 proc 색인을 종결자 셸과 아닌 셸이 같이 부른다");
        if (tstore) *tstore = (BOOLEAN)c->tstore;
        return c->win; }
    c->term = (UINT8)(term > 0);
    g_pbake_term = (BOOLEAN)(term > 0); g_pbake_tstore = FALSE;
    {   const int iw = jit_stkproc_bake1(ix, mode, 0u), in = (iw >= 0) ? jit_stkproc_bake1(ix, mode, 1u) : -1;
        g_pbake_term = FALSE;
        c->tstore = (UINT8)g_pbake_tstore;
        if (tstore) *tstore = g_pbake_tstore;
        if (iw < 0 || in < 0) { c->bad = 1u; return (UINT8 *)0; }
        g_stub_proc[iw].win = g_stub_proc[in].win = g_stub_proc[iw].lo;
        g_stub_proc[iw].nw  = g_stub_proc[in].nw  = g_stub_proc[in].lo;
        c->win = g_stub_proc[iw].lo;
        c->nw  = g_stub_proc[in].lo;
        if (g_jst_fire) serial_printf("[jit] §stkproc: proc %u · 모드 %x 구움 (창 %u B · 비창 %u B · 인라인)\n", (UINT64)ix, (UINT64)mode,
                      (UINT64)(g_stub_proc[iw].hi - g_stub_proc[iw].lo), (UINT64)(g_stub_proc[in].hi - g_stub_proc[in].lo));
        return g_stub_proc[iw].lo; }
}
static UINT8 *jit_stkproc_get(unsigned ix, UINT8 mode) { return jit_stkproc_get_t(ix, mode, -1, (BOOLEAN *)0); }

/* ★자리 옮기기의 전제 — 항등 사상이 디코더 자리 배열(`ce->lops`, LOP_MAX) 안이어야 한다. */
_Static_assert((unsigned)LOP_MAX >= JLINK_MAX_OPND,
               "디코더 자리 배열이 소괄호 인자 상한보다 짧다");


/* ══ §irq-window — 블록을 «끊지 않고» 인터럽트 창을 연다 ═══════════════════
 *
 * 초인종 **하나**(lock-free)를 인라인으로 본다: `__pic_irq_dirty`(레벨 — 「배달 못 한 IRQ 가
 * 있다」).  서 있으면 이 명령까지 «커밋하고» 깨끗하게 side-exit 한다 (`rip = cum[kcommit]`) —
 * 다음 경계가 IRQ 를 배달한다.  비어 있으면 **그대로 블록을 이어 간다**.
 * ★`g_jit_exit`(엣지 — 호스트 선점·spark·외부)은 여기서 **안 본다** (2026-09-17): 그건
 *   홉(체인 루프)의 검사이고, 창이 있는 블록은 곧 끝나 홉이 어차피 본다.  둘의 뜻과 자리는
 *   `jit_emit.h` §irq-window.
 *
 * ★★창을 여는 데 블록도 체인도 끊을 필요가 없다.  끊으면 그 자리마다 블록이
 *   쪼개져 값을 치른다 (`975e3e3d` 가 IN/OUT 에서 그걸 하다 NeoPaint 20% 를 잃었다).
 * ★★2층 (2026-09-12) — 부르는 자리가 **하나**다: 번역 루프의 §apply 뒤.  「이 명령 뒤에
 *   창을 연다」는 디코더의 사실(`fx.opens_window` — IN/OUT·PAUSE)이거나 그림자 명령의
 *   끝(`sets_shadow` 의 다음 명령)이고, 둘 다 같은 지점(`cum[ninsn]` 까지 커밋)이다.
 *   STI 자체는 창을 열면 안 되고(계약 ①), 그림자가 끝나는 인접 명령의 경계에서
 *   반드시 열려야 한다(계약 ②) — 그 판정은 루프가 `was_open` 으로 한다.
 * ★호스트 플래그를 깬다 (`cmp`) — 부르기 «전» 에 잔류를 내려야 한다. */
/* ★바이트는 `jit_emit.h` 의 `je_doorbell_ask/je_irq_window_ring` 한 벌이다 — proc 의 `again`
 *   도 같은 것을 굽는다 (거기는 exit 도 하나 더 묻고, 주소는 재배치 자리표시자).
 *   여기는 «어디에 끼우나» 만 정한다.
 * ★모양 둘 — **번역 시간에 `flags_live` 로 고른다** (②, 2026-09-17).  명령 경계에서 플래그는 늘 잔류라 보통은 jrcxz 판이다 —
 *   cmp 판은 명령 «안» 에서 플래그를 이미 내린 자리(종결자의 flush 뒤 등)뿐:
 *   · 죽어 있으면 cmp 판: 물음 하나 + `jne DO_EXIT` → 폴스루가 곧 CONT (3 명령, 플래그 깸 — 죽어
 *     있으니 상관없다).
 *   · 살아 있으면 jrcxz 판(`jit_emit.h` §doorbell-jrcxz): 플래그를 «안 깬다» — 앞의 flush 도 뒤
 *     소비자의 재적재도 없다.  나가는 길(DO_EXIT)만 잔류 플래그를 파일에 «내리고» 간다 —
 *     경계가 IRQ 를 밀 때 그 rflags 가 스택에 실리므로 빠뜨리면 ISR 이 낡은 플래그를 본다
 *     (tcpuirq shad_flags 폼이 ZF 로 문다).  폴스루는 플래그가 산 채로 이어진다.
 *   ★호출처는 이제 창 «앞» 에서 flush 하지 않는다 — 판정과 flush 가 한 자리(여기)다. */
/* ══ §flat-guard — 데이터 세그먼트 적재가 모드 워드(FLAT)를 «실제로» 바꿨을 때만 블록을 떠난다 ══════════════
 *
 * FLAT(= PE ∧ ¬VM ∧ ES·SS·DS 셋 다 평탄)은 블록 키다.  ES/SS/DS 적재는 그 비트만 바꿀 수 있으므로 번역은 적재에서
 * 끊지 않고 이어 가고, 적재 «뒤» 에서 그 비트가 블록의 것과 갈렸나만 본다 — SMC 자가검사와 같은 모양(명령은 끝까지 ·
 * 무효가 됐을 때만 이 명령까지 커밋하고 나간다).  평탄 블록: 실은 세그먼트가 평탄하지 않으면 나간다.  비평탄 블록:
 * 실은 세그먼트와 나머지 둘이 전부 평탄할 때만 나간다.  판정식은 `jit_seg_is_flat_data` 그대로 (base 0 · limit
 * FFFFFFFF · 속성 & 0x9E == 0x92 — 속성은 256 칸 표).
 * ★플래그를 안 깬다 (명령 경계 불변식): RCX 를 RSI 에 대피하고 `jrcxz`·`not`·`movzx` 만 쓴다 — IRQ 창의 jrcxz 판과 같다.
 * 나가는 길: `jit_mode_dirty = 1` → 초인종(`g_jit_side_exit` — 없으면 C 가 done < ninsn 을 bail 로 분류해 VM 으로 보낸다)
 * → 이 명령까지 커밋. */
static UINT8 g_flat_attr_nz[256];                   /* 0 = 평탄 데이터 속성 ((x & 0x9E) == 0x92) · 1 = 아니다 */
static UINT8 g_flat_db_nz[256];                     /* 속성 높은 바이트: 0 = D/B 섰다 (SS 가 32 비트 — FLAT 의 조건) · 1 = 아니다 */
static UINT8 g_zd_attr_nz[256];                     /* §zd-axis — 0 = 아래로 확장 데이터 속성 ((x & 0x9E) == 0x96) · 1 = 아니다 */
static UINT8 g_eu_ok_nz[256];                      /* §eu-axis — 0 = ES · DS 로 EU 에 들어간다 ((x & 0x9C) ≠ 0x94 — 아래로 확장 데이터 아님) · 1 = 아니다 */
static UINT8 g_popf_tf_nz[256];                    /* §popf-guard — RFLAGS 바이트 1: 1 = TF 섰다 */
static UINT8 g_bit2_01[256];                       /* §popf-guard — 바이트 2 의 비트 2 (RFLAGS.AC · CR0.AM = 비트 18) */
static UINT8 g_popf_ac_mis[2][4];                  /* §popf-guard — [블록 무장] [AM + AC] → 1 = 무장이 갈렸다 */
static UINT8 g_db0_nz[256];                         /* §eu-axis — 속성 높은 바이트: 0 = D/B 꺼짐 (SS 가 16 비트 — EU16 의 조건) · 1 = 아니다 */
static void jit_flat_attr_init(void)
{
    for (unsigned x = 0; x < 256u; x++) g_flat_attr_nz[x] = (UINT8)(((x & 0x9Eu) == 0x92u) ? 0u : 1u);
    for (unsigned x = 0; x < 256u; x++) g_flat_db_nz[x]   = (UINT8)(((x << 8) & VM_SEG_ATTR_DB) ? 0u : 1u);
    for (unsigned x = 0; x < 256u; x++) g_zd_attr_nz[x]   = (UINT8)(((x & 0x9Eu) == 0x96u) ? 0u : 1u);
    for (unsigned x = 0; x < 256u; x++) g_db0_nz[x]       = (UINT8)(((x << 8) & VM_SEG_ATTR_DB) ? 1u : 0u);
    for (unsigned x = 0; x < 256u; x++) g_eu_ok_nz[x]     = (UINT8)(((x & 0x9Cu) != 0x94u) ? 0u : 1u);
    for (unsigned x = 0; x < 256u; x++) { g_popf_tf_nz[x] = (UINT8)(x & 1u); g_bit2_01[x] = (UINT8)((x >> 2) & 1u); }
    for (unsigned v = 0; v < 4u; v++) { g_popf_ac_mis[0][v] = (UINT8)(v == 2u); g_popf_ac_mis[1][v] = (UINT8)(v != 2u); }
}
static UINT32 g_flat_next_rip;                       /* §flat-hop — 가드를 낸 명령의 다음 rip (번역 루프가 세운다) */
#include "jem_guard.inc"   /* 평탄 가드 · 창 (emit/guard.jem) */
/* cls: 블록이 가정한 분류 — 0 일반 · 1 Z0 · 2 FLAT · 3 ZD · 4 EU32 · 5 EU16.  적재 뒤 실제 분류가 그와 다를 때만 나간다 (`jit_mode_compute` 와 같은 식). */
/* ★§guard-shared — 판정 몸은 공용 (스텁 페이지 · `jit_build_flat_guards`) · 자리는 `call [표]` + 출구 한 벌.  JIT_GUARD_INLINE=1 이면 옛 펼친 판
 *   (대조군).  표가 안 섰으면 (굽기 실패) 펼친 판. */
static UINT64 g_flat_guard_fn[6][6];
static BOOLEAN g_flat_guard_shared;
static void jit_emit_flat_guard(jit_emit_t *e, UINT8 seg, UINT8 cls, UINT32 kcommit, UINT8 flags_live)
{
    const unsigned is32 = (g_xlate_mode & JIT_MODE_IS32) ? 1u : 0u;
    if (g_flat_guard_shared && seg < 6u && cls < 6u && g_flat_guard_fn[seg][cls]) {
        (void)jem_flat_guard_site_tab[is32](e, (UINT32)(UINTN)&g_flat_guard_fn[seg][cls], flags_live,
                                           je_exit_v(JIT_RET(kcommit, JIT_RET_KIND_MODE), FALSE), g_flat_next_rip);
        return;
    }
    (void)jem_flat_guard_tab[seg][cls][is32](e, flags_live, je_exit_v(JIT_RET(kcommit, JIT_RET_KIND_MODE), FALSE), g_flat_next_rip);
}
static void jit_build_flat_guards(void)
{
    const char *gi = getenv("JIT_GUARD_INLINE");
    UINT32 cap = JIT_STUB_PAGES * 4096u, pos = g_jit_stub_pos;
    if (gi && *gi == '1') { serial_print("[jit] §guard-shared: 끔 (JIT_GUARD_INLINE=1 — 평탄 가드를 자리마다 펼친다)\n"); return; }
    for (unsigned s_ = 0; s_ < 6u; s_++)
        for (unsigned c_ = 0; c_ < 6u; c_++) {
            jit_emit_t e = { g_jit_stub_page + pos, 0, cap - pos, 0, 0, 0 };
            (void)jem_flat_guard_body_tab[s_][c_](&e);
            if (e.overflow) { jit_strict_die("§guard-shared", "스텁 페이지가 찼다"); return; }
            g_flat_guard_fn[s_][c_] = (UINT64)(UINTN)(g_jit_stub_page + pos);
            pos = (pos + e.len + 15u) & ~15u;
        }
    g_jit_stub_pos = pos;
    g_flat_guard_shared = TRUE;
    serial_printf("[jit] §guard-shared: 평탄 가드 판정 몸 36 벌 공용 (스텁 페이지 · 자리는 call [표] + 출구 한 벌 · JIT_GUARD_INLINE=1 대조군)\n");
}

/* §popf-guard — ac: 0 AC 안 봄 (CPL3 아님) · 1 블록 = #AC 무장 안 됨 · 2 블록 = 무장됨.  TF 는 늘 본다. */
static void jit_emit_popf_guard(jit_emit_t *e, UINT8 ac, UINT32 kcommit, UINT8 flags_live)
{
    (void)jem_popf_guard_tab[ac][(g_xlate_mode & JIT_MODE_IS32) ? 1u : 0u](e, flags_live, je_exit_v(JIT_RET(kcommit, JIT_RET_KIND_MODE), FALSE), g_flat_next_rip);
}

static void jit_emit_irq_window(jit_emit_t *e, UINT32 kcommit, UINT8 *flags_live)
{
    (void)jem_irq_window_tab(e, flags_live, je_exit_v(kcommit, FALSE));
}

static void jit_emit_blkring_head(jit_emit_t *e, UINT32 lin);   /* §blkring-stub — 정의는 jit_driver.inc 뒤 */
static void jit_emit_jprof_head(jit_emit_t *e, UINT32 ent);    /* JIT_PROF — 정의는 blkring 머리 곁 */
static UINT32 jit_emit_icnt_head(jit_emit_t *e);              /* §icnt */
extern int g_icnt_on;

/* ══ ★§budget-bridge — 이분 예산을 «명령어체 사이» 에서 직접 깎는다 (2026-09-21, 사용자 설계) ═══
 *
 * 옛 모델은 예산을 «블록 크기 캡 + 캐시 거부 + 체인 OFF + 블록마다 서비스» 로 흉내 냈다.  그
 * 넷이 게스트가 도는 코드를 바꿔서(체인 없음·블록 조각남·IRQ 굶김) JIT 단독과 좌표계가 30 배
 * 어긋났다 — 실측 2026-09-21: 같은 스냅샷에서 JIT 단독은 2.6 M 명령 뒤 GPF, 버짓은 80 M 을
 * 돌아도 같은 루프.  «N 이후/이전» 판정이 성립하지 않는 도구였다.
 *
 * 새 모델 = 블록도 체인도 안 끊고 명령마다 브릿지 한 벌 (★§ibridge — 고정 모양 호출 · 몸은 스텁, 아래 `jit_build_ibridge`):
 *     예산 칸 0 → 이 명령 «앞» 에서 나간다 (플래그 불변 — jrcxz) · 아니면 깎는다 (lea — 플래그 불변)
 *   나가는 길: 잔류 플래그 merge ; ring(jit_exit + side_exit) ; epilogue(k)
 * 폴스루는 플래그·레지스터가 산 채로 이어진다(flush 없음).  DO_EXIT 은 IRQ 창의 나가는 길과
 * 같은 깨끗한 side-exit(k 명령 커밋)이고, run.c 가 `budget_left == 0` 을 보고 영구 HV 로 넘긴다.
 * ∴ «JIT 이 정확히 N 명령을 돌고 N+1 번째에서 HV» — 블록 경계·체인과 무관하고, 블록 안 되돌기
 *   (블록 안 되돌기)도 회전마다 지난다 (브릿지가 `g_xlate_hoff[k]` 뒤에 놓여 되돌기 착지가 브릿지다).
 * ★번역 시간에 예산이 무장돼 있을 때만 놓인다(`jit_budget_bridge_on`).  핸드오프 뒤 A20 폴백
 *   창이 이 블록을 다시 돌 수 있으므로 run.c 는 핸드오프 때 `budget_left = ~0` 으로 «다시는
 *   안 울리게» 한다.  블록 바이트가 명령마다 ≤ ~130 B 커지므로 §insn-bound 풀에 `g_jit_glue_extra`
 *   를 더한다 (사용자: 「예산 있을 땐 상한을 더 크게」). */
UINT32 g_jit_glue_extra;                           /* §xcount — 무장 시 192, 아니면 0 (run.c jit_xcount_arm 이 세운다) */
extern BOOLEAN g_xcount_on;                        /* run.c §xcount — 브릿지 무장 (예산·TRAP·JIT_RECORD/REPLAY·JIT_GCOUNT) */
static inline BOOLEAN jit_budget_bridge_on(void) { return g_xcount_on; }
/* §fam-count — 이 명령의 케이스 칸을 하나 올린다: 예산 브릿지의 «깎기» 와 같은 모양(플래그·레지스터 불변,
 * RSI 대피).  변위는 disp32 로 굽고 자리를 돌려준다 — 케이스는 몸체를 낸 뒤에 채운다 (`jit_fam_patch`). */
static void jit_emit_fam_bridge(jit_emit_t *e, UINT32 *at_ld, UINT32 *at_st)
{
    je_mov_rr_w(e, 4u, JR_RSI, JR_RCX);                       /* mov esi, ecx               */
    je_load_d32(e, JR_RCX, 8, JR_BASE, JIT_FAM_OFF);          /* mov rcx, [base+fam+칸]     */
    *at_ld = e->len - 4u;
    je_lea_d64(e, JR_RCX, JR_RCX, 1);                         /* lea rcx, [rcx+1]           */
    je_store_d32(e, JR_RCX, 8, JR_BASE, JIT_FAM_OFF);         /* mov [base+fam+칸], rcx     */
    *at_st = e->len - 4u;
    je_mov_rr_w(e, 4u, JR_RCX, JR_RSI);                       /* mov ecx, esi               */
}
/* §fam-unk — 명령의 케이스: 이미 읽은 명령 바이트에서 오피코드 키만 뽑는다 (디코드 없음).
 *   접두사를 지나 1 바이트 오피코드(0..255) 또는 `0F xx`(256..511), 그룹 명령이면 modrm.reg 로 가른다. */
static BOOLEAN fam_unk_is_group(UINT32 op)
{
    if (op < 256u)
        return (op >= 0x80u && op <= 0x83u) || op == 0x8Fu || op == 0xC0u || op == 0xC1u || op == 0xC6u || op == 0xC7u
            || (op >= 0xD0u && op <= 0xD3u) || (op >= 0xD8u && op <= 0xDFu) || op == 0xF6u || op == 0xF7u
            || op == 0xFEu || op == 0xFFu;
    op -= 256u;
    return op == 0x00u || op == 0x01u || op == 0x18u || (op >= 0x71u && op <= 0x73u) || op == 0xAEu || op == 0xBAu || op == 0xC7u;
}
static UINT32 fam_unk_key(const UINT8 *ib)
{
    UINT32 q = 0;
    while (q < 14u) {
        UINT8 pb = ib[q];
        if (pb == 0x66 || pb == 0x67 || pb == 0xF2 || pb == 0xF3 || pb == 0x26 || pb == 0x2E || pb == 0x36 ||
            pb == 0x3E || pb == 0x64 || pb == 0x65 || pb == 0xF0) { q++; continue; }
        break;
    }
    UINT32 op = ib[q];
    if (op == 0x0Fu && q < 13u) { op = 256u + ib[q + 1]; q++; }
    UINT32 reg = (fam_unk_is_group(op) && q < 14u) ? ((UINT32)ib[q + 1] >> 3) & 7u : 0u;
    return op * 8u + reg;
}
static void jit_fam_patch(jit_emit_t *e, UINT32 at_ld, UINT32 at_st, UINT8 dc_mode)
{
    UINT32 mi = (dc_mode & 4u) ? 1u : !(dc_mode & 2u) ? 0u : (dc_mode & 1u) ? 3u : 2u;   /* 리얼·V86·PM16·PM32 */
    UINT32 slot = g_fam_case * 4u + mi;
    if (slot >= JFAM_SLOTS) slot = mi;                        /* 번호가 넘치면 미분류 */
    INT32 d = JIT_FAM_OFF + (INT32)(slot * 8u);
    if (e->overflow || at_st + 4u > e->len) return;
    for (UINT32 i = 0; i < 4u; i++) {
        e->buf[at_ld + i] = (UINT8)((UINT32)d >> (8u * i));
        e->buf[at_st + i] = (UINT8)((UINT32)d >> (8u * i));
    }
}

/* ══ ★§ibridge — 명령 경계 브릿지 스텁 (DESIGN-JIT-EMIT-C §9) ══════════════════════════════════════════
 *
 * 브릿지는 측정·디버그 노브 판에만 난다 (예산 §xcount · EIP 표적 §trap-eip · 케이스 계수 §fam-count).  블록에는 고정 모양
 * 하나만 굽는다 (emit/guard.jem `ibridge`): `mov esi, 출구값(이 명령 «앞» 까지 커밋)` · [`mov edi, 케이스 칸 변위`] ·
 * [`mov r8d, EIP 표적 + 1`] · `call [rbp + ibridge[조합]]`.  몸은 조합 (예산 1 · EIP 2 · 케이스 4) 마다 한 벌이다:
 *     push rcx                                          ; RCX = ECX 의 집 — 대피
 *   [예산]  mov rcx, [rbp+budget] ; jrcxz EXIT ; lea rcx, [rcx-1] ; mov [rbp+budget], rcx
 *   [EIP]   mov ecx, r8d ; jrcxz NOEIP ; movabs r9, &arm[-1] ; mov ecx, [r9 + 4·rcx] ; jrcxz EIPHIT (0 = 무장) ; NOEIP:
 *   [케이스] mov rcx, [rbp+rdi] ; lea rcx, [rcx+1] ; mov [rbp+rdi], rcx
 *     pop rcx ; ret
 *   EIPHIT: g_trap_eip_idx = r8d − 1 (run.c `jit_budget_hit` 가 받아 발화)
 *   EXIT:   pop rcx ; lea rsp, [rsp+8] (반환 주소를 버린다 — 블록 깊이) ; push rsi ; 잔류 플래그 merge ; ring ; pop rsi ; ret
 * ★플래그를 안 깬다 (jrcxz · lea · mov · push/pop · call/ret 뿐) — 폴스루는 잔류 플래그가 산 채로 이어진다.
 * ★나가는 길의 ret 는 블록의 출구 (집은 산다 — 명령 경계) 다: ESI 에 번역이 구운 출구값 (§pacer 사이클 포함) 이 그대로 있다.
 * ★조합이 칸 번호라 노브가 나중에 켜지거나 꺼져도 옛 블록은 자기 모양의 스텁을 부른다 — 여덟 칸을 늘 묶는다. */
extern int g_trap_eip_idx;                     /* run.c — 스텁이 절대주소로 적는다 */
static void jit_build_ibridge(void)
{
    UINT8 *page = (UINT8 *)(UINTN)pmm_alloc_pages(1u);
    if (!page) jit_strict_die("§ibridge", "RWX 페이지를 못 얻었다");
    UINT32 pos = 0;
    for (unsigned cb = 1u; cb < 8u; cb++) {
        jit_emit_t e; __builtin_memset(&e, 0, sizeof e); e.buf = page + pos; e.cap = 4096u - pos; e.homes_live = 1u;
        UINT32 s_ex[1] = { 0 }, s_hit = 0, s_noeip = 0, ne = 0;
        je_u8(&e, 0x51);                                                  /* push rcx               */
        if (cb & 1u) {
            je_load_d(&e, JR_RCX, 8, JR_BASE, JIT_BUDGET_OFF);            /* mov rcx, [rbp+budget]  */
            s_ex[ne++] = je_jrcxz_fwd(&e);                                /* jrcxz EXIT             */
            je_lea_d64(&e, JR_RCX, JR_RCX, -1);                           /* lea rcx, [rcx-1]       */
            je_store_d(&e, JR_RCX, 8, JR_BASE, JIT_BUDGET_OFF);           /* mov [rbp+budget], rcx  */
        }
        if (cb & 2u) {
            je_mov_rr_w(&e, 4u, JR_RCX, JR_R8);                           /* mov ecx, r8d           */
            s_noeip = je_jrcxz_fwd(&e);                                   /* jrcxz NOEIP (표적 아님) */
            je_movabs(&e, JR_R9, (UINT64)(UINTN)&g_trap_eip_arm[0] - 4u); /* r9 = &arm[-1] (표적 + 1 로 짚는다) */
            je_rex_x(&e, 4u, JR_RCX, JR_RCX, JR_R9); je_u8(&e, 0x8B);
            je_mem(&e, JR_RCX, JR_R9, JR_RCX, 2u, 0, 0);                  /* mov ecx, [r9 + rcx*4]  */
            s_hit = je_jrcxz_fwd(&e);                                     /* jrcxz EIPHIT (0 = 무장) */
            je_patch_fwd8(&e, s_noeip);                                   /* NOEIP:                 */
        }
        if (cb & 4u) {
            je_rex_x(&e, 8u, JR_RCX, JR_RDI, JR_BASE); je_u8(&e, 0x8B);
            je_mem(&e, JR_RCX, JR_BASE, JR_RDI, 0u, 0, 0);                /* mov rcx, [rbp + rdi]   */
            je_lea_d64(&e, JR_RCX, JR_RCX, 1);                            /* lea rcx, [rcx+1]       */
            je_rex_x(&e, 8u, JR_RCX, JR_RDI, JR_BASE); je_u8(&e, 0x89);
            je_mem(&e, JR_RCX, JR_BASE, JR_RDI, 0u, 0, 0);                /* mov [rbp + rdi], rcx   */
        }
        je_u8(&e, 0x59); je_u8(&e, 0xC3);                                 /* pop rcx ; ret          */
        if (cb & 2u) {
            je_patch_fwd8(&e, s_hit);                                     /* EIPHIT:                */
            je_movabs(&e, JR_R9, (UINT64)(UINTN)&g_trap_eip_idx);         /* g_trap_eip_idx = r8d − 1 */
            je_rex(&e, 0, JR_RCX, JR_R8); je_u8(&e, 0x8D); je_modrm_d(&e, JR_RCX, JR_R8, -1);   /* lea ecx, [r8-1] */
            je_store_d(&e, JR_RCX, 4, JR_R9, 0);                          /* mov [r9], ecx          */
        }                                                                 /* (EXIT 으로 떨어진다)    */
        for (unsigned q = 0; q < ne; q++) je_patch_fwd8(&e, s_ex[q]);    /* EXIT:                  */
        je_u8(&e, 0x59);                                                  /* pop rcx                */
        je_u8(&e, 0x48); je_u8(&e, 0x8D); je_u8(&e, 0x64); je_u8(&e, 0x24); je_u8(&e, 0x08);   /* lea rsp, [rsp+8] */
        je_u8(&e, 0x56);                                                  /* push rsi               */
        jb_flags_merge(&e);                                               /* 잔류 플래그 → 파일 (명령 경계: 언제나 LIVE) */
        je_irq_window_ring(&e, (UINT64)(UINTN)&g_jit_exit, (UINT64)(UINTN)&g_jit_side_exit);
        je_u8(&e, 0x5E); je_u8(&e, 0xC3);                                 /* pop rsi ; ret (블록 출구) */
        if (e.overflow) jit_strict_die("§ibridge", "스텁 페이지가 찼다");
        g_ibridge_stub[cb] = page + pos;
        pos += (e.len + 15u) & ~15u;
    }
}

/* ══ §shadow-settle — 그림자 명령이 «블록 안에서» 끝났다는 회계 ═══════════════
 *
 * 설정자(STI/MOV SS/POP SS)는 런타임에 `int_shadow = 2` 를 세운다.  그 카운터는
 * run.c 가 명령마다 하나씩 깎아 「자기 + 다음 한 개」를 막는 **폴백**이다.  그런데
 * 융합이 걸리면 그림자 명령이 **이 블록 안에서 이미 돌았으므로** 그 몫을 여기서
 * 정산해야 한다 — 안 하면 블록 종료 감소가 1 을 남겨 **그림자가 한 명령 길어진다**
 * (실측: `tcpuirq` sti_shadow 가 B|C 대신 C|D 에서 착지했다). */
static void jit_emit_shadow_settle(jit_emit_t *e)
{
    je_store_imm_d(e, 1u, JR_BASE, JIT_SHADOW_OFF, 0u);   /* 레지스터·플래그 불변 */
}

/* ================================================================== */
/* native x87 (FPU) block bracket + reg-form emit — DESIGN-JIT-X87 M1 */
/* ================================================================== */

/* ══ ★★§x87-chain-entry — 블록 안 첫 FP op 앞의 CR0.EM|TS 가드 ══════════════════════════════════════════
 *
 * x87 은 창 안에서 늘 얹혀 있다 (§x87-always — `jit_load_cpu` 가 들여오고 `jit_store_cpu` 가 내보낸다).  ∴ 블록 안에서 x87 은 언제나 얹혀 있고, 이 프롤로그에 남는 일은 하나다: 게스트가
 * CR0.EM(코프로세서 에뮬)·CR0.TS(게으른 FPU)를 세웠으면 x87 op 이 #NM 을 받아야 한다.  블록 캐시 키(gpa+모드)에
 * EM/TS 가 없어서 번역 때 못 굳히므로 실행 때 본다.
 * ★호스트 EFLAGS 를 «안» 깬다 (플래그 잔류가 산 채로 지나간다): `test` 대신 ECX 로 표 한 칸을 읽고 `jrcxz` 로 가른다
 *   — 초인종·스탬프 자검과 같은 모양.  ECX 는 ESI 로 대피했다 되돌린다 (ESI 는 명령 경계의 스크래치).
 * ★#NM 팔은 드물다: ECX 복원 → [잔류 플래그 → 파일] → [집 내림] → `jit_fpu_block_nm` → `je_epilogue(k)` (이 명령 «전»
 *   까지 커밋 — 블록 중간에서도 나므로 `k` 다).  리얼 모드면 겹이 예약을 안 해 바일이 VM 으로 간다 (IVT 의 #NM). */
static const UINT8 g_x87_emts_tab[256] = {
#define X87_EMTS_ROW(r) ((r)&0xC)?1:0, ((r+1)&0xC)?1:0, ((r+2)&0xC)?1:0, ((r+3)&0xC)?1:0, ((r+4)&0xC)?1:0, ((r+5)&0xC)?1:0, ((r+6)&0xC)?1:0, ((r+7)&0xC)?1:0, \
                        ((r+8)&0xC)?1:0, ((r+9)&0xC)?1:0, ((r+10)&0xC)?1:0, ((r+11)&0xC)?1:0, ((r+12)&0xC)?1:0, ((r+13)&0xC)?1:0, ((r+14)&0xC)?1:0, ((r+15)&0xC)?1:0
    X87_EMTS_ROW(0x00), X87_EMTS_ROW(0x10), X87_EMTS_ROW(0x20), X87_EMTS_ROW(0x30), X87_EMTS_ROW(0x40), X87_EMTS_ROW(0x50), X87_EMTS_ROW(0x60), X87_EMTS_ROW(0x70),
    X87_EMTS_ROW(0x80), X87_EMTS_ROW(0x90), X87_EMTS_ROW(0xA0), X87_EMTS_ROW(0xB0), X87_EMTS_ROW(0xC0), X87_EMTS_ROW(0xD0), X87_EMTS_ROW(0xE0), X87_EMTS_ROW(0xF0)
#undef X87_EMTS_ROW
};
static void jit_emit_fpblock_prologue(jit_emit_t *e, UINT32 k, UINT8 flags_live, UINT8 mmx)
{
    UINT8 hl = e->homes_live;
    UINT32 over_;
    if (e->host_stack != 0u) jit_strict_die("§x87-chain-entry", "브래킷 안에서 CR0 가드가 불렸다 (#NM 팔의 CALL 정렬)");
    (void)jem_fp_guard_tab(e, (UINT32)(UINTN)&g_x87_emts_tab[0], &over_);                                               /* EM|TS 둘 다 0 이면 over 로 · 아니면 NM 팔 */
    if (flags_live) jb_flags_merge(e);                              /* C 로 나간다: 잔류 플래그 → 파일 */
    if (hl) je_flush_homes(e);
    if (mmx) (void)jem_fp_mmx_call_tab(e);                                           /* c → jit_fpu_block_mmx (§c1-simd-guard) */
    else     (void)jem_fp_nm_call_tab(e);                                            /* c → jit_fpu_block_nm */
    je_epilogue(e, k);                                                               /* 이 명령 «전» 까지 커밋 */
    e->homes_live = hl;                                                              /* 흔한 길은 NM 팔을 안 지났다 */
    je_patch_fwd(e, over_);
}

/* ★★§x87-silicon-trap (2026-09-12) — 여기 있던 `jit_emit_x87_exc_pre`(op 앞 fxsave)와
 * `jit_emit_x87_exc_arm`(op 뒤 fnstsw/test/억제/조기 종료)은 **지웠다**.  네이티브
 * 블록이 게스트 CW 그대로 돌아 실리콘이 결과 억제와 «다음 waiting op 에서 #MF» 를
 * 정의대로 하고, 우리는 SIGFPE 를 받는다 (`fpu.c` §x87-silicon-trap). */

/* ★★§x87-ptr — FOP/FCS/FIP + FDP/FDS 그림자는 방출기(`jit_fast_gen.inc`)가 x87 명령과 같이 낸다.  FIP 의 재료
 * 「이 명령의 오프셋」은 배치의 사실 `JLINK_TC_CUR_RIP`, rip 폭은 문맥 `rw`. */


/* Native reg-form (mod==3) x87 classifier.  The guest opcode+modrm pass through
 * verbatim on the resident host FPU (native ≡ ih_x87 delegation, same raw bytes
 * on the same host FPU); the class tells the emitter how the op interacts with
 * the host INTEGER EFLAGS so the flags_live machinery is spliced correctly:
 *
 *   X87RC_PLAIN — touches neither GP regs nor host EFLAGS (ST file / SW condition
 *     codes only).  D8/DC/DE arith+FCOM, D9 FLD/FXCH/FNOP + every D9 E0-FF unary
 *     & transcendental (FCHS/FABS/FSQRT/FSIN/FCOS/FPTAN/FYL2X/FLD1…/FTST/FXAM),
 *     DD FFREE/FST/FSTP/FUCOM — pure passthrough (DESIGN-JIT-X87 M1).
 *   X87RC_FCMOV — FCMOVcc ST0,ST(i) (DA/DB C0-DF): READS host ZF/PF/CF, so the
 *     emitter primes them from c->rflags (je_load_flags) when no host flags are
 *     live.  Writes no flags.
 *   X87RC_FCOMI — FCOMI/FUCOMI (DB E8-F7) / FCOMIP/FUCOMIP (DF E8-F7): WRITES host
 *     ZF/PF/CF and clears OF/SF/AF — the full 0x8D5 arith set — so the emitter
 *     marks flags_live for the block-boundary merge.
 *   X87RC_NONE — stays on ih_x87: DA E9 FUCOMPP + reserved, DB E0-E4 control
 *     (FNINIT/FNCLEX/FSETPM), DF E0 FNSTSW AX (→GP reg, no oracle), DD F0-FF.
 *
 * `modrm & 0x3F` is the reg:rm sub-op selector (mod==3 already established). */
typedef enum { X87RC_NONE = 0, X87RC_PLAIN, X87RC_FCMOV, X87RC_FCOMI } x87_regclass_t;
/* ── ★★§x87-reg-ud — reg-form(mod=11) 의 «예약 인코딩» 표 (2026-09-18, 사용자 지시) ──────────────────
 *
 * 정본 = Bochs `cpu/decoder/fetchdecode_x87.h` 의 `BX_IA_ERROR` 항목 (op 8 × modrm C0~FF 64 = 비트 64 개씩).
 * 호스트 실리콘(Ryzen) 실측과 **정확히 일치**한다 — 열여덟 인코딩을 직접 실행해 SIGILL 로 확인했다
 * (별칭 FSTP1·FCOM2·FCOMP3·FFREEP·FNOP 는 실행되고 표에서도 유효).  86Box 만 이것들을 NOP 로 둔다.
 * ★왜 표인가: 우리는 x87 reg-form 을 **게스트 바이트 그대로** 실리콘에 태운다.  예약 인코딩이 그 길로
 *   가면 호스트 #UD = SIGILL = **VMM 사망** (게스트가 유발할 수 있는 호스트 사망).  VM 폴백이 없는
 *   JIT(QEMU·Bochs)의 답은 하나 — 디코더가 표로 가르고 무효면 게스트 #UD 를 «합성» 한다.  호스트
 *   트랩으로 잡는 건 1 차 기구가 못 된다(호스트와 게스트 CPU 모델이 다르다 — FENI/FSETPM 은 호스트에서 NOP).
 * ★FPLEGACY(DB E0/E1/E4) 는 여기 없다 — 방출기(`x87nop`)가 먼저 받는다. */
static const UINT64 g_x87_reg_ud[8] = {
    /* D8 */ 0ull,
    /* D9 */ (0x7Full << 0x11) | (3ull << 0x22) | (3ull << 0x26) | (1ull << 0x2F),   /* D1-D7 · E2-E3 · E6-E7 · EF */
    /* DA */ (0x1FFull << 0x20) | (0x3FFFFFull << 0x2A),                          /* E0-E8 · EA-FF */
    /* DB */ (7ull << 0x25) | (0xFFull << 0x38),                                   /* E5-E7 · F8-FF */
    /* DC */ 0ull,
    /* DD */ 0xFFFFull << 0x30,                                                    /* F0-FF */
    /* DE */ (1ull << 0x18) | (0x3Full << 0x1A),                                   /* D8 · DA-DF */
    /* DF */ (0x7Full << 0x21) | (0xFFull << 0x38),                                /* E1-E7 · F8-FF */
};
static inline BOOLEAN x87_reg_is_ud(UINT8 op, UINT8 modrm)
{ return (g_x87_reg_ud[op - 0xD8u] >> (modrm & 0x3Fu)) & 1ull; }

static x87_regclass_t x87_reg_class(UINT8 op, UINT8 modrm)
{
    UINT8 sub = (UINT8)(modrm & 0x3Fu);
    switch (op) {
    case 0xD8: case 0xD9: case 0xDC: case 0xDE: return X87RC_PLAIN;   /* arith/FCOM/unary/transcendental */
    case 0xDD: return sub <= 0x2Fu ? X87RC_PLAIN : X87RC_NONE;        /* FFREE/FST/FSTP/FUCOM ST(i) · F0-FF 예약 → #UD (아래 방출 자리) */
    case 0xDA: return sub <= 0x1Fu ? X87RC_FCMOV                        /* FCMOVB/E/BE/U (C0-DF) */
                    : sub == 0x29u ? X87RC_PLAIN                       /* E9 FUCOMPP — C0~C3 만 쓴다(호스트 EFLAGS 무관) = PLAIN (2026-09-18, 사용자 지시; V 단 ⑨ 뒤 갭이었다) */
                    : X87RC_NONE;
    case 0xDB: return sub <= 0x1Fu ? X87RC_FCMOV                       /* FCMOVNB/NE/NBE/NU (C0-DF)       */
                    : (sub >= 0x28u && sub <= 0x37u) ? X87RC_FCOMI     /* FUCOMI(E8-EF)/FCOMI(F0-F7)      */
                    : X87RC_NONE;                                      /* E0-E4 control → ih_x87          */
    case 0xDF: return (sub >= 0x28u && sub <= 0x37u) ? X87RC_FCOMI     /* FUCOMIP(E8-EF)/FCOMIP(F0-F7)    */
                    : X87RC_NONE;                                      /* E0 FNSTSW AX → ih_x87           */
    default:   return X87RC_NONE;
    }
}

/* ── ★★X4 — mem-form 피연산자의 «호스트 주소» 를 낸다 ─────────────
 *
 * 정수 경로의 게이트를 **그대로** 지나고 (PG · 페이지 걸침 · TLB valid/tag/fast/
 * accessed[/dirty] · 권한 · 쓰기면 SMC 라인과 §store-native 게이트 워드), 마지막 한
 * 줄만 갈린다: 값을 옮기는 대신 **`lea` 로 호스트 주소**를 낸다.  그러면 x87 명령이
 * 게스트 페이지를 **직접** 읽고 쓴다 — 복사도 staging 버퍼도 write-back 계약도 없다.
 *
 * ★게이트가 떨어지면 겹 하나(`jit_x87_ptr`)가 TLB 를 채워 다시 시도하고, 그것도
 *   못 주면(페이지 걸침·MMIO·레거시 창·코드 라인·워치포인트) **바일**한다 — 그
 *   명령은 `ih_x87` 위임이 받는다.  즉 «못 하는 경우» 는 이미 있는 경로로 간다.
 * ★상주 FP 는 바일 자리에서 flush 를 «안» 낸다 — 창 안에서 x87 은 늘 얹혀 있다 (§x87-always).
 * ★플래그 투명 브래킷(pushfq)을 «안» 쓴다.  상주 구간의 규약이 그것이고
 *   (`host_stack == 0`), 대신 들어오며 잔류를 앉힌다.
 * 성공하면 **RAX = 피연산자의 호스트 주소**. */
/* ★§mat-hole x87 (2026-10-05) — `m` = 재료 (본문의 x87 명령 두 바이트 — 게스트 opcode|modrm, ModRM 은 [rsi]).  있으면 이 구멍이
 *   포인터 뒤에 명령 자체를 내고(창이면 gs = 폴트 자리) 그 머리를 트랩 자리로 돌려준다 (`g_jl_trap_site`).  창 착지는
 *   gs 없는 사본 + 같은 op 의 둘째 트랩 자리 (fp-site `off2`).  잔류 폼만. */
static void jit_x87_mat_put(jit_emit_t *e, const jlink_material_t *m, BOOLEAN gs)
{
    if (!m) return;
    if (!g_win_cnt_off) g_mat_hole_n[gs ? 4 : 5]++;
    g_jl_trap_site = e->len;
    (void)jlink_mat_put(e, m, gs);
}
static BOOLEAN jit_emit_x87_ptr(jit_emit_t *e,
                                const jea_t *J, UINT32 k, UINT8 *flags_live,
                                UINT8 wflags, const jlink_material_t *m)
{
    /* ★`wflags` — 비트 0 쓰기 · 비트 1 «제어»(env 폼: 겹이 포인터 그림자를
     *   안 적는다).  둘째 비트는 느린 겹에만 간다 — 빠른 길은 그림자를 안 적는다. */
    BOOLEAN store = (wflags & 1u) != 0u;
    UINT32  len   = J->w ? (UINT32)J->w : 512u;    /* ★w=0 = 512 (FXSAVE/FXRSTOR m512 — 빠른 길 없음) */
    /* ★§x87m-res — 집이 산 자리(잔류 렌더된 x87 mem 폼)면 집을 한 바이트도 안 깬다: EA 머리는 «집에서», 결과 포인터는
     *   RSI 에만 (RAX = 게스트 EAX 의 집).  본문의 두 바이트는 [rsi] 를 읽는다 (디코더가 ModRM 을 그렇게 고친다).
     *   집이 죽은 자리(wrap 몸 — SIMD·env)는 옛 모양 그대로: 파일에서 EA, RAX 에도 포인터. */
    const BOOLEAN res = (wflags & 8u) && e->homes_live;
    if (m && !res) { g_jlink_place_why = "x87 재료: 잔류 폼이 아니다"; return FALSE; }
    /* ★★§mem-b (2026-09-27) — 비트 3 «keep»: x87 mem 폼은 구멍이 플래그를 «산 채로» 돌려준다 (본문이 잔류를 안 내린다).
     *   B 판이면 빠른 길이 중립이고 느린 길만 칸에 앉혔다 되올린다.  A 판이면 옛 모양 뒤에 되올리기를 붙인다. */
    /* ★§xmm-r2 — 정렬 폼 (MOVAPS·MOVDQA — 비트 2) 은 B 판을 안 탄다: B 판은 아래 정렬 검사 (`simd_align` — 플래그를 깬다) 를
     *   안 지난다.  A 판의 빠른 길 (16 B 꼬리) 이 받는다. */
    if ((wflags & 8u) && *flags_live && J->w != 0u && !(wflags & 4u)
        && jit_mem_b_use(e, J, store)) {
        if (jit_mem_b_tail_idx((UINT8)J->w) < 0) jit_strict_die("x87 B 꼬리", "폭이 없다");
        if (e->host_stack != 0u) jit_strict_die("§x87-slow-stub", "브래킷 안에서 불렸다 — 되감기 깊이가 어긋난다");
        const BOOLEAN win = res && jit_win_front(store, (UINT8)J->w);   /* §win-frag — 잔류 폼만 (본문이 [rsi] 를 읽고 쓴다) */
        const BOOLEAN np = win && jit_win_np_ok(J);              /* §win-np */
        if (J->shift > 3u || J->seg >= 6u || J->add || JEA_EA_IN_RSI(J)
                || (J->base != 0xFFu && J->base >= 8u) || (J->index != 0xFFu && J->index >= 8u)) {
            g_jlink_place_why = "x87 B: EA 꼴이 x87_b 밖 (블록 꼴은 늘 안이다)"; return FALSE; }
        {
            /* 합친 판 + 뒤집은 꼬리 (창이면 블록 끝 공용 착지 · 아니면 착지를 DONE 자리에서) — jem 한 줄기 (`x87_b`) */
            const unsigned ak = (J->a32 == JEA_A32_STACK) ? 2u : J->a32 ? 1u : 0u;
            const unsigned sf = (ak != 2u || JIT_IS_SS32B0(g_xlate_mode)) ? 0u : g_mem_b ? 1u : 2u;
            const BOOLEAN dseg = (J->seg == VM_SEG_ES || J->seg == VM_SEG_SS || J->seg == VM_SEG_DS);
            const unsigned gsh = (JIT_IS_FLAT(g_xlate_mode) && dseg) ? 0u : (JIT_IS_ZD(g_xlate_mode) && dseg) ? 2u : (JIT_IS_Z0(g_xlate_mode) && dseg) ? 1u : 3u;
            const unsigned cpl3 = (g_xlate_mode & JIT_MODE_CPL3) ? 1u : 0u;
            if (gsh == 0u) g_flat_skips++;
            if (!win && g_win_xl && !g_win_cnt_off) g_win_tlbtail[1]++;
            if (!jem_x87_b_tab[win ? 1u : 0u][np ? 1u : 0u][res ? 1u : 0u][gsh](e, (UINT8)ak, J->base, J->index, J->shift, J->disp, (UINT8)sf, J->seg,
                    (UINT8)store, (UINT8)(J->w - 1u), g_win_wfl, g_win_wfa, (UINT8)!g_mem_b, (UINT8)cpl3, (UINT8)(J->w == 1u),
                    jea_p_of(J), k, len,
                    (UINT32)JIT_SLOWSTUB_DISP(JIT_SLOWSTUB_X87 + (unsigned)(wflags & 7u) * 2u + (e->homes_live ? 1u : 0u)),
                    (UINT8)((wflags & 7u) * 2u + (e->homes_live ? 1u : 0u) + (np ? 0x80u : 0u)), m)) return FALSE;
            if (win) g_win_did = TRUE;
            if (m && !g_win_cnt_off) g_mat_hole_n[win ? 4 : 5]++;
            g_mem_b_front++;
            return TRUE;
        }
    }
    if (wflags & 8u) g_mem_a_front++;
    BOOLEAN keep = (wflags & 8u) != 0u;
    jb_flush_flags(e, flags_live);          /* 게이트·CALL 이 호스트 EFLAGS 를 깬다 */
    {
        UINT32 segs[EA_ST_SITES]; int nseg = 0, si;
        UINT32 jdone = 0, ok;
        /* ★★레버 3 이 여기 닿는다 (2026-09-18, 사용자 지시) — 꼬리가 옛 `jit_emit_load/store_tail_live`(게이트 여섯 줄,
         *   ≈140 B)에서 잔류 꼬리 `jit_emit_res_tail`(§tlb-tags — 태그 비교 하나, 65~218 B)로.  x87 접근이 잔류 접근과
         *   같은 값을 낸다.  결과는 RSI = 호스트 포인터 → `mov rax, rsi` (본문의 두 바이트가 [rax] 를 읽는다 — SIMD
         *   lowering 도 RAX 를 주소로 나르므로 규약은 그대로).
         * ★EA 머리는 **파일에서** (`jit_emit_fast_ea_head_to_j`, 그대로) — 집에서 읽는 잔류 머리(`jit_emit_res_ea_head`)를
         *   못 쓰는 이유: 이 구멍은 wrap 몸 안이고, SIMD 폼은 구멍 «앞» 에 게이트 겹(`jit_helper_simd_gate`)이 있어
         *   RAX/RCX/RDX 집이 이미 깨져 있다.  파일은 wrap 의 flush-8 이 정본으로 만들었다.
         * ★폭: 잔류 꼬리 스텐실은 {1,2,4,6,8,10} — m80(10)도 빠른 길을 탄다 (§x87-m80).  env 폼(w=0)은 겹으로. */
        int    ti   = jit_res_tail_idx((UINT8)J->w, store, (g_xlate_mode & JIT_MODE_CPL3) != 0u);
        BOOLEAN fast = J->w != 0u && ti >= 0 && jit_ac_w_ok(J->w) &&
            (res ? jit_emit_res_ea_head(e, J, store, segs, &nseg) == 0     /* §x87m-res — 집에서 (플래그는 위에서 내렸다) */
                 : jit_emit_fast_ea_head_to_j(e, J, store, segs, &nseg) == 0);
        if (fast) jit_emit_ac_gate(e, J->w, segs, &nseg);       /* §ac-axis */
        if (fast) jdone = jit_emit_res_tail(e, (UINT8)J->w, store);   /* RSI = 호스트 포인터 · nbytes 구멍은 놓기가 등록 */
        for (si = 0; si < nseg; si++) je_patch_fwd(e, segs[si]);   /* §seg-gate → slow */
        /* ★§x87-slow-stub (④) — 느린 팔은 공용 스텁: 자리 = 그릇·k·len (27 B, 전 ≈47 B + 집이 살아 있으면 flush 32).
         *   wflags·homes 는 축(어느 칸).  스텁은 RSI = 포인터로 돌아오거나 블록을 떠난다(위임). */
        if (e->host_stack != 0u) jit_strict_die("§x87-slow-stub", "브래킷 안에서 불렸다 — 되감기 깊이가 어긋난다");
        (void)jem_x87_slow_call_tab(e, jea_p_of(J), k, len,      /* rsi = 편 그릇 (값) · edi = k · r11d = len */
                                    (UINT32)JIT_SLOWSTUB_DISP(JIT_SLOWSTUB_X87 + (unsigned)(wflags & 7u) * 2u + (e->homes_live ? 1u : 0u)));
        (void)ok;
        if (fast) je_patch_fwd(e, jdone);                      /* done: RSI = 포인터 (두 길 다) */
        if (!res) (void)jem_rax_rsi_tab(e);                    /* SIMD 는 [rax] 를 읽는다 (x87 은 [rsi]) */
        /* ★`simd` — 비트 2: 16 B 접근의 정렬 #GP(0).  호스트 페이지가 4 K 정렬이라
         *   `host & 15 == lin & 15` 다.  폴트 = 재시작 (rip 은 이 명령).  ★겹의 정렬 검사가
         *   아니라 «여기» 인 이유: 빠른 길이 겹을 안 지난다. */
        if ((wflags & 4u) && !res) {
            UINT32 al_;
            (void)jem_simd_align_tab(e, &al_);                 /* jz aligned · 아니면 jit_raise_fault(13, 0) */
            je_epilogue(e, k);                                 /* 폴트 예약 → 나간다 */
            je_patch_fwd(e, al_);
        } else if (wflags & 4u) {
            /* ★§sse-mem — 잔류 판: 포인터는 RSI 에만 (RAX = 게스트 EAX 의 집) → `test sil, 15`.  폴트 팔은 C 를 부르므로 집을 먼저
             *   내린다 (RAX·RCX·RDX 집이 깨진다).  플래그는 위 `jb_flush_flags` 로 죽어 있다. */
            const UINT8 hl_ = e->homes_live;
            UINT32 al_;
            je_u8(e, 0x40); je_u8(e, 0xF6); je_u8(e, 0xC6); je_u8(e, 0x0F);   /* test sil, 15 */
            al_ = je_jcc_fwd(e, 0x4);                                         /* jz aligned */
            if (hl_) je_flush_homes(e);
            e->homes_live = 0u;
            je_mov_imm(e, JR_RDI, 13u);
            je_mov_imm(e, JR_RSI, 0u);
            je_movabs(e, JR_RAX, JIT_C_ADDR(jit_raise_fault));
            je_call_reg(e, JR_RAX);
            je_epilogue(e, k);                                 /* 폴트 예약 → 나간다 */
            e->homes_live = hl_;                               /* 흔한 길은 팔을 안 지났다 */
            je_patch_fwd(e, al_);
        }
    }
    if (keep && !*flags_live) {                                  /* §mem-b — A 판 keep: 칸에서 되올린다 (RAX 보존) */
        /* 잔류: 포인터는 RSI 에만 — `je_load_flags` 가 RSI 를 쓴다 */
        (void)jem_x87_keep_tab[res ? 1u : 0u](e); *flags_live = 1u;
    }
    jit_x87_mat_put(e, m, FALSE);
    return TRUE;
}

/* ★블록 안 되돌기 — 목적지 rip 이 이 블록 안의 «이미 낸» 명령 시작인가.  k′ ≤ k (k′ == k 는 `jmp $` 류 자기 스핀).  16 비트 감김은 델타가
 *   커져 저절로 걸러진다.  못 찾으면 -1. */
static int jit_inblock_target(UINT32 k, UINT32 target_rip)
{
    UINT32 d = target_rip - g_xlate_rip; UINT32 q;
    if (d > (UINT32)g_xlate_cum[k]) return -1;
    for (q = 0; q <= k; q++) if ((UINT32)g_xlate_cum[q] == d) return (int)q;
    return -1;
}
static UINT32 jit_pace_inblk_body(UINT32 k, UINT32 kt);   /* 명령 레코드 뒤에 정의 (jit_plan_run.inc) */
/* ★블록 안 뒤로 점프의 «팔».  cc = 0xFF 면 무조건(jmp).  목적지는 명령 경계라 «호스트 = 게스트 플래그» 로 들어온다
 *   (§flags-resident).  모양:
 *     jcc !cc → SKIP · mov esi,ecx · mov ecx,[&g_jit_exit] · jrcxz CONT · mov ecx,esi · (EXIT)
 *     CONT: mov ecx,esi · jmp host_off[k′]          (플래그를 안 깬다)
 *     EXIT:  mov edi,목적지 rip · mov esi,(k+1)|JUMPED<<16 · jmp → 블록의 공유 나가는 팔
 *     SKIP:
 *   ★나가는 팔(merge · rip 쓰기 · ret)은 초인종이 울릴 때만 돈다 — 자리마다 두지 않고 블록 끝에 한 벌
 *     (`jit_emit_inblock_exits`).  자리는 그 팔로 가는 rel32 를 `g_ibx[]` 에 적는다 (개수는 `jit_statics_t` — 되감기에 딸려 간다).
 *   ★초인종은 절대 주소 `[abs32]` 로 본다 — 뒤로 가는 엣지(번역 꼬리)와 같은 모양이다.
 *   ★목적지가 CR0 가드를 «이미 낸 뒤» 의 자리면 뛰는 자리도 그래야 한다 (`g_xlate_fpu`) — 호출처가 걸렀다.  집은 두 자리 다 살아 있다. */
#define JIT_IBX_MAX 64u
static struct { UINT32 site; } g_ibx[JIT_IBX_MAX];
static BOOLEAN jit_inblock_room(const jit_emit_t *e) { return e->ibx_n && *e->ibx_n < JIT_IBX_MAX; }
#include "jem_flow.inc"   /* 블록 안 되돌기 (emit/flow.jem) */
static void jit_emit_inblock_jump(jit_emit_t *e, UINT8 cc, UINT32 k, UINT32 kt, UINT32 tgt_rip, UINT8 *flags_live)
{
    /* ★§flags-resident — 목적지는 명령 경계라 언제나 «호스트 = 게스트 플래그» 로 들어온다 — 이 명령 안에서 내렸으면 jem 이 먼저 올린다.
     *   §pacer 0 끔 · 1 청구 · 2 청구 + 소진 검사 (소진 갈래는 청구를 되돌리고 초인종 출구로 — JUMPED, done = k+1). */
    const unsigned pc = (g_pace_on >= 2u) ? 2u : (g_pace_on ? 1u : 0u);
    (void)jem_inblock_jump_tab[cc != 0xFFu][pc]
        (e, flags_live, cc, tgt_rip, je_exit_v(JIT_RET(k + 1u, JIT_RET_KIND_JUMPED), FALSE), pc ? jit_pace_inblk_body(k, kt) : 0u, g_xlate_hoff[kt]);
}
/* ★블록 안 되돌기 — 블록의 공유 나가는 팔 (한 벌).  들어올 때 EDI = 목적지 rip, ESI = 이탈값, 집은 살아 있다.
 *   호스트 플래그가 게스트 것이라 파일로 merge 한다 — merge 가 RSI·RDI 를 스크래치로 쓰므로 둘을 스택에 건넨다.
 *   rip 은 64 비트로 쓴다 (`mov edi,imm32` 가 상위를 0 으로 — 옛 `mov [rip+4],0` 과 같다). */
static void jit_emit_inblock_exits(jit_emit_t *e, UINT8 n)
{
    UINT32 at, q;
    if (!n) return;
    at = e->len;
    je_u8(e, 0x56); je_u8(e, 0x57); jb_flags_merge(e); je_u8(e, 0x5F); je_u8(e, 0x5E);   /* push rsi · push rdi · merge · pop rdi · pop rsi */
    je_store_d(e, JR_RDI, 8, JR_BASE, (int)offsetof(jit_cpu_t, rip));          /* mov [rip], rdi */
    je_exit_to_c(e, TRUE);                                                       /* ret (집은 살아 있다) */
    for (q = 0; q < n; q++) {
        UINT32 s = g_ibx[q].site, rel = at - (s + 4u);
        if (s + 4u > e->len) { e->overflow = 1; return; }
        e->buf[s] = (UINT8)rel; e->buf[s+1] = (UINT8)(rel>>8); e->buf[s+2] = (UINT8)(rel>>16); e->buf[s+3] = (UINT8)(rel>>24);
    }
}

static void jit_plan_add_cyc(UINT32 k, UINT32 cyc);   /* §pacer — 명령 레코드에 사건 비용 (jit_plan_run.inc) */
#include "jit_fast.inc"   /* §fast — 명령 꼴별 직접 방출기 (유일한 번역기) */
static int jit_xlate_fused(const UINT8 *ib, const jpre_t *pre, UINT8 mode, jit_emit_t *e,
                           jit_block_t *b, UINT32 k, UINT8 *flags_live,
                           UINT32 blk_pg, jit_insn_facts_t *fx)
{
    (void)b; (void)fx;
    /* §op82 (12-07) — 82 /r ib = 80 /r ib (ADD … CMP r/m8, imm8 의 32 비트 별칭 · 64 비트 모드에만 #UD — 우리 게스트엔 없음).
     *   방출기의 표 · 꼴이 80 만 알아 VM 리프로 갔다 (XP 사용자 모드 `82 c2 30` · `82 8d f6 …`) → 하이퍼바이저 없는 판은 틈으로
     *   멈췄다.  바이트를 80 으로 바꾼 사본으로 번역한다 (길이 · 의미 같음). */
    UINT8 ib82[16];
    if (pre->p < 15u && ib[pre->p] == 0x82u) {
        __builtin_memcpy(ib82, ib, 15); ib82[15] = 0; ib82[pre->p] = 0x80u; ib = ib82;
    }
    const int r = jit_fast(ib, pre, mode, e, flags_live, k, blk_pg);
    if (r) { g_xs.fast_placed = TRUE; return r; }
    if (g_xs.jf_short) { e->overflow = 0; return 0; }                    /* 블록에 안 들어간다 — 번역 고리가 되감고 블록을 끝낸다 */
    jf_scream(ib, mode);                                               /* 맡은 옵코드의 유효한 인코딩을 못 냈다 — 시끄럽게 */
    return 0;                                                          /* 블록 끝 — VM 이 이 명령을 돈다 */
}


/* Translate a basic block starting at (dc_gpa, dc_mode).  Returns the native
 * entry (NULL if nothing was translatable here) and the instruction/byte
 * counts.  The block stays within the start physical page so all SMC stamp
 * lines are contiguous. */


/* ★§flags-resident — 블록 머리 스탬프 자검의 즉치: `lea ecx, [rcx + imm]` 가 0 이면 같다 → imm = −스탬프.
 *   머리를 굽는 자리와 «살리기» 가 이것 하나로 적는다. */

/* NULL 이면 `*out_end` 가 사유다: 첫 명령에서 끊긴 이유(JEND_*) 또는 JEND_ARENA(꼬리가 안 들어간다).
 * JEND_STRADDLE 이면 `*out_fetch_bad` = 그 명령이 못 읽은 첫 선형 주소 — 번역 실패가 아니라 페치 폴트다. */
/* ★§straddle-tail — 걸친 블록의 꼬리 검사 (정의는 jit_driver.inc 뒤 — 그 인코더를 쓴다) */
UINT8 g_jit_straddle_fail;                           /* 검사가 틀려 나갔다 — C 가 그 블록을 버린다 (abs32) */
#define JIT_STRADDLE_CHK_MAX 240u                    /* 검사 한 벌의 최대 바이트 (번역 루프의 용량 검사) */
static void jit_emit_straddle_check(jit_emit_t *e, UINT32 k, UINT32 lin_off, const UINT8 *tb, UINT32 tn);
/* 미커버 끝의 오피코드 히스토그램 (JIT_STATS) — 번역 루프의 끝 판정이 부른다. */
static void jit_note_break_op(const UINT8 *ib)
{
    if (g_jit_stats) {                  /* coverage break (NOT arena overflow) */
        UINT32 q = 0; BOOLEAN rep = FALSE;
        while (q < 14) {                    /* walk past prefixes to real opcode */
            UINT8 pb = ib[q];
            if (pb==0x66||pb==0x67||pb==0x26||pb==0x2E||pb==0x36||
                pb==0x3E||pb==0x64||pb==0x65||pb==0xF0) { q++; continue; }
            if (pb==0xF2||pb==0xF3) { rep = TRUE; q++; continue; }
            break;
        }
        UINT32 bi = ib[q];
        if (bi == 0x0F && q + 1 < 15) bi = 256u + ib[q+1];
        g_jit_break_op[bi]++;
        if (rep) g_jit_break_rep++;
    }
}
#include "jit_ilen.inc"       /* §ilen — 명령 길이 (앱 자체 표) */
#include "jit_plan_run.inc"   /* §one-pass — 명령 기록과 재생 */
static BOOLEAN g_xlate_shadow_entry;   /* §shadow-entry — 이번 번역은 그림자를 안고 들어온다 (C 조회가 세운다) */
/* 꼬리의 rip 저장 — rip = v (상위 32 비트 0).  v < 2^31 이면 `mov qword [rbp+rip], imm32` 하나 (부호 확장이 상위를 0 으로) ·
 *   아니면 dword 둘 (`mov dword [rip], v ; mov dword [rip+4], 0`). */
#include "jem_tail.inc"   /* 블록 꼬리의 엣지 팔 · §gl 칸 (emit/tail.jem) */
static jit_fn jit_translate_body(vcpu_t *v, jit_cpu_t *c, jit_block_t *b, UINT32 dc_gpa,
                                 UINT8 dc_mode, BOOLEAN is32,
                                 UINT16 *out_ninsn, UINT32 *out_nbytes,
                                 UINT8 *out_end, UINT32 *out_fetch_bad);
/* §win-a — A 판(BMI2 없음)의 번역은 BMI2 를 한 바이트도 안 낸다 (`je_vex_rr` 가 표시 · 여기서 멈춘다). */
static jit_fn jit_translate(vcpu_t *v, jit_cpu_t *c, jit_block_t *b, UINT32 dc_gpa,
                            UINT8 dc_mode, BOOLEAN is32,
                            UINT16 *out_ninsn, UINT32 *out_nbytes,
                            UINT8 *out_end, UINT32 *out_fetch_bad)
{
    g_je_no_bmi2 = (UINT8)!g_mem_b; g_je_bmi2_bad = 0u;
    if (__builtin_expect(dc_gpa == 0x7C00u, 0)) { extern void kvm_boot_sector_seen(void), vmm_boot_code_ran(void); kvm_boot_sector_seen(); vmm_boot_code_ran(); hyb_post_end("부트 섹터"); }   /* §kpit-late (kvm.c) — JIT 에서 돈 부트 섹터 */
    jit_fn fn = jit_translate_body(v, c, b, dc_gpa, dc_mode, is32, out_ninsn, out_nbytes, out_end, out_fetch_bad);
    g_je_no_bmi2 = 0u;
    if (g_je_bmi2_bad) jit_strict_die("§win-a", "A 판 번역이 BMI2 를 냈다 (이 호스트 밖에서는 #UD)");
    return fn;
}
/* 원본 트레일러 한 페이지 몫 — 번역이 인출로 본 바이트와 같다 (번역 중 게스트 메모리는 안 바뀐다 · RAM 아닌 코드 페이지는 인출과
 *   같은 `mem_read8`). */
static void jit_src_fill(UINT8 *dst, UINT32 gpa, UINT32 n)
{
    if (gpa_in_ram(gpa, n)) __builtin_memcpy(dst, guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFFu), n);
    else for (UINT32 i = 0; i < n; i++) dst[i] = mem_read8(gpa + i);
}
static jit_fn jit_translate_body(vcpu_t *v, jit_cpu_t *c, jit_block_t *b, UINT32 dc_gpa,
                                 UINT8 dc_mode, BOOLEAN is32,
                                 UINT16 *out_ninsn, UINT32 *out_nbytes,
                                 UINT8 *out_end, UINT32 *out_fetch_bad)
{
    *out_end = 0xFFu;                            /* 사유를 안 적은 NULL — 페치 폴트가 아니다 */
    /* Emit into a scratch buffer, then place the finished block into the arena
     * (copy-and-patch).  Decoupling emit from placement lets the
     * arena allocate exactly e.len (size-class) and reclaim freed blocks; the
     * memcpy is relocation-safe because a block is position-independent (all
     * external refs are absolute to stable addresses — helpers, globals — and all
     * internal jumps are rel32; the EA descriptors ride as immediates). */
    static UINT8 scratch[JIT_PRO_MAX + 8u + JIT_BLOCK_CODE_MAX + JEM_INSN_ROOM];   /* 링 끈 판 · 머리 + 몸 · + jem 여유 (꼬리는 칸 끝까지 쓴다 — jem 조각은 칸을 안 본다) */
    g_xlate_mode = dc_mode;                      /* §seg-gate — b->mode is set only AFTER this returns */
    g_land_n = 0; g_land_far = FALSE; g_land_fail = FALSE;   /* 착지 칸 — 블록 번역은 안 쓴다 (착지는 jem 방출 함수 안의 고정 라벨) · 굽기 (jpr) 의 몫 */
    g_x87w.on = FALSE;                            /* §x87-land — 앞 블록이 못 적고 끝난 인자를 안 물려받는다 */
    {   const BOOLEAN hot_ = (BOOLEAN)(g_win_on && win_selfkill_hot(dc_gpa >> 12));   /* §win0 */
        g_win_xl = (BOOLEAN)(g_win_on && (!(dc_mode & JIT_MODE_PG) || g_win_pg_on) && !hot_);   /* §win0 · §win-pg — PG=1 은 창 두 벌 */
        if (hot_) sg_slowpg_note(dc_gpa >> 12); }                                    /* 창 없이 서는 블록 — 식으면 버린다 */
    jit_xc_fill();                               /* §xc — 모드 · 창이 정해졌다 */
    /* §smc-blkcap · §stub-cap — 부드러운 상한 (그 명령 «앞» 에서 끊는다 · 첫 명령은 늘 간다 · 버퍼는 그대로).  스텁 노브가 켜졌을
     *   때만 줄인다: SMC 로 죽는 페이지 64 B — 실제 낸 바이트라 명령 몇 개 (환경값 JIT_SMC_BLKCAP 이 있으면 그것) · 그 밖의 블록 `g_stub_blkcap` (기본 4096 B,
     *   JIT_STUB_BLKCAP).  노브를 끄면 예전 그대로 (SMC 1024 B · 일반 없음 — 대조축은 큰 블록). */
    const BOOLEAN sg_hot_ = (g_sg_blkcap && sg_blkcap_hot(dc_gpa >> 12));
    const UINT32 blkcap = jit_stub_on() ? (sg_hot_ ? (g_sg_blkcap_env ? g_sg_blkcap : 64u) : g_stub_blkcap)
                                          : (sg_hot_ ? g_sg_blkcap : 0u);
    g_xlate_rip  = (UINT32)(is32 ? (c->rip & 0xFFFFFFFFu) : (c->rip & 0xFFFFu));   /* 진입 rip (b->rip 과 같은 식) — 블록 키의 항 */
    /* ── ★블록 «머리» (몸 «앞» — 몸은 머리 바로 뒤에서 이어 낸다) ──
     *   publish `cur` (SMC 가드·SIGFPE·드라이버가 «지금 블록» 을 여기서 읽는다 — 엣지로 들어와도 맞게)
     *   머리는 번역 «앞» 에 낸다 — 내용이 블록 시작에 정해지고 (`cur` · 감사 자검), 링 판은 몸을 그 뒤에 곧장 낸다 (§ring-direct).
     *   (자기수정 자검은 없다 — 코드 페이지 쓰기는 §smc-guard 핸들러가 블록을 죽인다.)  감사 축의 진입 자검만. */
    /* ★§ring-direct — 링 판은 꼬리에 최대 크기를 비우고 머리 · 몸 · 트레일러를 제자리에 곧장 쓴다 (복사 없음).  링을 끈 대조 판만
     *   스크래치에 내고 크기별 빈에 복사한다.  최대 = 맨 클래스 (머리 + 몸 + 트레일러의 최대 — static_assert) + jem 여유.
     * ★몸은 머리 «뒤» 에서 이어 낸다 (`e.len` 이 머리 길이에서 시작) — 몸이 기록하는 오프셋 (fps · 즉치 자리 · 엣지 · 스텁 · proc 자리) 이
     *   처음부터 블록 (`fn`) 기준이다 (§9.18 — 배치가 오프셋을 밀지 않는다).  방출 상태도 머리 · 몸이 한 벌이다 (§9.4). */
    UINT8 *const ring_at = g_jit_ring ? jit_ring_reserve(g_jit_class_bytes[JIT_NCLASS - 1] + JEM_INSN_ROOM + 8u) : (UINT8 *)0;
    UINT8 *const xbuf = ring_at ? ring_at : scratch;
    jit_emit_t e = { xbuf, 0, JIT_PRO_MAX + 8u, 0, 0 , 0 };
    e.homes_live = 1u;                           /* 머리에서는 집이 산 채 (호출자가 올렸다) */
    {
        unsigned q;
        if ((UINT64)(UINTN)b < 0x80000000ull) {
            je_u8(&e, 0x48); je_u8(&e, 0xC7); je_modrm_d(&e, 0, JR_BASE, JIT_CUR_DISP); je_u32(&e, (UINT32)(UINTN)b);   /* mov qword [rbp+cur], imm32 */
        } else {
            je_movabs(&e, JR_RSI, (UINT64)(UINTN)b); je_store_d(&e, JR_RSI, 8, JR_BASE, JIT_CUR_DISP);
        }
        /* ★감사(JIT_LINK_AUDIT=1) — 진입 자검: 「이 블록에 온 rip·모드가 블록의 키와 같은가」.  링크된 엣지가
         *   엉뚱한 블록으로 뛰면 조용히 틀리는 부류라, 감사 축에서는 블록 머리가 스스로 잰다 (BAD → 플래그 + STALE 이탈,
         *   C 가 `g_jit_bad_entry` 를 보고 죽인다).  16 비트 CS 는 하위 16 만 (상위는 보존되는 값). */
        UINT32 bad_sites[2]; unsigned nb = 0;
        if (g_jit_link_audit) {
            /* ★§flags-resident — 감사의 `cmp` 는 플래그를 깬다: 브래킷으로 감싼다 (감사 축 전용, 기본 꺼짐). */
            je_u8(&e, 0x9C);                                                   /* pushfq */
            if (dc_mode & JIT_MODE_IS32) { je_u8(&e, 0x81); je_modrm_d(&e, 7, JR_BASE, (int)offsetof(jit_cpu_t, rip)); je_u32(&e, g_xlate_rip); }
            else { je_u8(&e, 0x66); je_u8(&e, 0x81); je_modrm_d(&e, 7, JR_BASE, (int)offsetof(jit_cpu_t, rip)); je_u16(&e, (UINT16)g_xlate_rip); }
            bad_sites[nb++] = je_jcc_fwd(&e, 0x5);
            je_u8(&e, 0x80); je_modrm_d(&e, 7, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode)); je_u8(&e, dc_mode);
            bad_sites[nb++] = je_jcc_fwd(&e, 0x5);
            je_u8(&e, 0x9D);                                                   /* popfq (통과) */
        }
        if (nb) {
            UINT32 over = je_jmp_fwd(&e);                                      /* jmp OVER (식은 갈래를 건너뛴다) */
            if (nb) {
                for (q = 0; q < nb; q++) je_patch_fwd(&e, bad_sites[q]);
                je_u8(&e, 0x9D);                                                /* BAD: popfq */
                je_u8(&e, 0xC6); je_u8(&e, 0x04); je_u8(&e, 0x25); je_u32(&e, (UINT32)(UINTN)&g_jit_bad_entry); je_u8(&e, 1);   /* mov byte [abs32], 1 → STALE 로 */
                jb_flags_merge(&e);                            /* ★§flags-resident — C 로 나간다: 산 플래그를 파일로 */
                je_exit_value(&e, JIT_RET(0u, JIT_RET_KIND_STALE));            /* STALE */
                je_u8(&e, 0xC3);                                               /* 머리에서는 집이 산 채 (호출자가 올렸다) */
            }
            je_patch_fwd(&e, over);                                            /* OVER: */
        }
        if (e.overflow) jit_strict_die("블록 머리", "버퍼가 찼다");
    }
    const UINT32 pron = e.len;
    /* ★꼬리(flush-8 32 B + FPU flush + 에필로그 7 B)의 자리를 **미리 뗀다**: 명령 루프는 `cap - 192` 까지만 쓰고
     *   꼬리를 낼 때 되돌린다.  전에는 명령이 꽉 채운 뒤 에필로그가 넘쳐 `return NULL`(갭 → 오라클 프리즈) 였다
     *   (실측: tcpusslm — 잔류 MEM 저장 13 개가 7747 B).  ★꼬리 예약 512 (팔 둘이 각각 merge·x87·창·스텁을 든다) */
    e.cap = pron + JIT_BLOCK_CODE_MAX - JIT_TAIL_RESERVE;
    je_prologue(&e);                             /* ★바이트 0 (DESIGN-RESIDENCY §2 블록 ABI) — 프레임·load-8 은 호출자(드라이버/트램펄린)의 것 */
    /* ★★균일 잔류 (DESIGN-RESIDENCY §12 ①): 집 여덟은 «호출자» 가 적재해 두고 부른다.  블록 안에서는
     *   집이 정본이고(낸 코드는 집만 만진다 · 겹 자리는 flush/reload 를 굽었다), 이탈 프리미티브 넷이
     *   `homes_live` 를 보고 죽어 있으면 되올린 뒤 나간다 — flush 는 호출자가 한 번. */
    e.homes_live = 1u;
    if (g_blkring_on)                             /* §blkring-stub — 블록 머리 한 줄 (노브 없으면 0 바이트) */
        jit_emit_blkring_head(&e, (UINT32)(c->seg[VM_SEG_CS].base + g_xlate_rip));
    if (g_jprof_on)                               /* JIT_PROF — 블록 머리 (노브 없으면 0 바이트) */
        jit_emit_jprof_head(&e, jprof_slot(dc_gpa, dc_mode, 0u));
    const UINT32 icnt_at = g_icnt_on ? jit_emit_icnt_head(&e) : 0u;   /* §icnt — 노브 없으면 0 바이트 */

    UINT32       startpg = dc_gpa & ~0xFFFu;
    UINT32       nbytes  = 0;
    UINT16       ninsn   = 0;
    /* ★§flags-resident (docs/cpu/DESIGN-FLAGS-RESIDENT.md) — 블록 진입 계약은 «호스트 EFLAGS = 게스트 산술 플래그».
     *   C 트램펄린·드라이버가 부르기 직전에 올리고(`jit_call_block`·`jit_build_driver`), 링크된 엣지는 산 채로 뛰어 온다. */
    g_xs.js = (jit_statics_t){ 0, 0, 0, 0, 0, 0 };      /* §jitstatics — 블록 시작 · 되감기 단위의 번역 상태 (§9.8 `g_xs`) */
    UINT8 fl_live = 1u;   /* ★§flags-resident — 이 명령 «안» 의 잔류 (번역 시점 지역 사실).  명령마다 1 로 시작한다 — 경계는 언제나 LIVE */
    /* ★x87 상주는 emit 상태가 «가리킨다» — 대상은 `g_xs.js` 안이라 명령 되감기
     *   (`g_xs = save_xs`)가 그대로 문다. */
    e.fpu_live = &g_xs.js.fpu_live;
    e.fps_n   = &g_xs.js.fps_n;                        /* §x87-silicon-trap — 〃 */
    e.imp_n   = &g_xs.js.imp_n;                        /* §imm-patch — 〃 */
    e.ibx_n   = &g_xs.js.ibx_n;                        /* ★블록 안 되돌기 — 〃 */
    e.sts_n   = &g_xs.js.sts_n;                        /* §stub2 — 〃 */
    e.prc_n   = &g_xs.js.prc_n;                        /* §opcall — 〃 */
    UINT32       srchash    = 2166136261u;        /* FNV-1a basis (JIT_STATS: false-SMC probe) */
#ifdef JIT_SPEEDTEST
    UINT64       t_dec = 0, t_emit = 0, _ts;       /* xlate sub-attribution */
#endif

    g_xlate_cum[0] = 0;
    b->ends_branch = 0;
    g_xs.term_store = FALSE;   /* §term-smc */
    b->no_chain = 0;
    b->mode_dirty = 0;                            /* §flat-axis */
    b->soft_edge = 0;                             /* §soft-edge */
    /* Block length cap.  Normally JIT_MAX_INSN (the cum[]/scratch arrays are sized
     * for it).  In markverify (the per-instruction sweep/diff oracle) cap at 1 so
     * every block is a single guest instruction.  This is what makes the JIT a
     * per-instruction executor for the diff oracle: the E6E9 region markers must
     * land on block boundaries (START snapshots BEFORE the template runs, END
     * compares AFTER), and JIT-vs-HV is compared one instruction at a time.
     * Checksum mode does NOT cap — it folds a whole-scenario result, so the natural
     * full-block path is the realistic thing to verify.  Performance builds never
     * set markverify.  Cold (block-build time only); arrays stay sized JIT_MAX_INSN. */
    /* ★명령 수 캡은 «없다» (2026-09-17) — `JIT_MAX_INSN` 은 라인 예산에서 유도된 배열 상한이라 블록이
     *   거기 닿기 전에 JEND_LINES/PAGE 가 먼저 끊는다.  markverify(1 명령)·이분 예산만 여기서 캡을 쓴다. */
    UINT16 max_insn = (jit_in_markverify() || g_jit_force_step1) ? 1u : JIT_MAX_INSN;
    /* Size the block to land exactly ON the budget — BOTH bisections need the
     * boundary to be an exact instruction count, they differ only in what happens
     * when it is reached.  (Capping only in HV mode made the chaining bisection
     * overshoot by whatever the last block had left: `1000008 insns reached` for
     * a budget of 1000000.) */
    /* §budget-bridge (2026-09-21) — 예산은 블록을 캡하지 않는다: 명령마다 놓이는 브릿지가 정확한
     *   경계에서 나간다.  옛 «잔여로 캡 / 소진이면 거절(return NULL)» 은 갔다. */
    /* Shadow-boundary state: TRUE once a shadow-setter (MOV SS / STI / POP SS, via
     * *sets_shadow) has been emitted but its 1 shadowed instruction has not yet
     * closed the shadow.  When the shadowed instruction is emitted, the block ends
     * AFTER it so the IRQ window opens there (faithful) — the shadow-setter and the
     * shadowed op FUSE into one block, no single-step.  If the block ends with the
     * shadow still open (shadowed insn uncovered / page / cap), an int_shadow=2
     * store is appended below so the run-loop gates the next block instead. */
    BOOLEAN tail_settle = FALSE, tail_window = FALSE;   /* ★E 종결자의 그림자 정산·IRQ 창은 꼬리의 팔마다 */
    BOOLEAN shadow_open = g_xlate_shadow_entry;     /* §shadow-entry — 그림자를 안고 들어오면 첫 명령이 그림자 명령이다 */
    const BOOLEAN not_step = (BOOLEAN)(!g_jit_force_step1 && !jit_in_markverify());   /* 블록 상수 — 1 명령 블록 (단일 스텝 · markverify) 이 아니다 */
    g_xlate_inblock_blk = not_step; g_xlate_shadow_open = shadow_open;
    /* §9.15 — 명령 경계 브릿지 (측정·디버그 노브 판만 바이트가 난다) 가 하나라도 있나: 블록 상수 — 기본 판은 명령마다 이것 하나만 본다 */
    const BOOLEAN insn_bridge = (BOOLEAN)(g_fam_on || jit_budget_bridge_on() || g_trap_eip_active);
    unsigned endr = JEND_BRANCH;                 /* §block-end — 아래 break 마다 채운다 */
    /* ★§straddle-tail — 페이지를 걸치는 명령(블록의 마지막)은 한 번 내 보고 «되감은» 뒤, 꼬리 바이트 검사를 먼저 내고 다시 낸다.
     *   꼬리 바이트에 기대는 명령은 이 하나뿐이다: 앞 명령들은 시작 페이지 안이라 키·스탬프가 이미 지킨다. */
    BOOLEAN sc_armed = FALSE; UINT8 sc_tb[15]; UINT32 sc_tn = 0, sc_off = 0;
    /* ★§one-pass — 명령마다 «디코드(행동 기록) → 곧장 재생».  레코드는 `g_plan[k]` 에 차례로 쌓고(페이서·블록 안 되돌기가
     *   읽는다), 끝 판정(못 냄·페치 걸침·CS 한계)과 걸침 꼬리 검사 무장은 길이를 안 «뒤», 내기 «전» 에 한다. */
    UINT32 planned_k = 0xFFFFFFFFu;
    fetch_pgc_t fpc = { 0u, (const UINT8 *)0 };   /* 이 블록의 인출 페이지 */
    g_plan_n = 0;
    if (g_pace_on) cpu_timing_block_start();
    for (;;) {
        if (ninsn >= max_insn)                                 { endr = JEND_CAP;  break; }
        /* ★§insn-bound — 명령 «시작» 에서 상한 한 번. */
        if (e.len + g_insn_bound_hand + g_jit_glue_extra + JIT_FLAGS_LOAD_LEN + (sc_armed ? JIT_STRADDLE_CHK_MAX : 0u) > e.cap) { endr = JEND_ARENA; break; }   /* §budget-bridge 몫은 런타임 · §flags-resident 명령 끝 load */
        if (((dc_gpa + nbytes) & ~0xFFFu) != startpg)          { endr = JEND_PAGE; break; }  /* stay in page */
        /* ★★라인 예산 — SMC 스탬프 커버는 블록당 `JIT_MAX_LINES`(8×128B)다.  넘기면
         * 초과 라인의 스탬프를 안 들고 가므로 그 바이트가 패치돼도 무효화가 안 걸린다
         * = **조용히 낡은 코드 실행**.
         * ★전에는 클램프(초과분을 그냥 버림) + 「64×15=960 < 1024 이라 안 닿는다」는
         *   전제였다.  그 계산은 **라인 정렬을 가정한다** — 오프셋 127 에서 시작하면
         *   897 바이트에서 이미 9 라인이라 전제가 성립하지 않았다.  여기서 **재면**
         *   전제가 필요 없다: 판정이 `dc_gpa`(실제 시작)에서 나온다.
         * ★`+15` 는 x86 최대 명령 길이다.  다음 명령의 길이를 아직 모르므로 그만큼
         *   보수적으로 잡는다 — 경계를 «걸치는» 명령이 와도 못 넘는다 (페이지 쪽이
         *   `straddle` 로 따로 다루는 그 문제를 여기서는 예산으로 흡수한다). */
        if ((dc_gpa & ((1u << DC_LINE_SHIFT) - 1u)) + nbytes + 15u
                > (JIT_MAX_LINES << DC_LINE_SHIFT))            { endr = JEND_LINES; break; }

        /* 15 바이트 창은 자리마다 한 번 — 이 명령의 계획 레코드 (`g_plan[ninsn].ib`) 가 가리킨다 · 디코더와 되감기가 같은 바이트를 본다. */
        const UINT8 *ib;
#ifdef JIT_SPEEDTEST
        _ts = tsc_rdtsc();
#endif
        UINT32 ins_ip = (g_xlate_rip + nbytes) & (is32 ? 0xFFFFFFFFu : 0xFFFFu);   /* 이 명령의 CS 오프셋 */
        const jplan_insn_t *pr = (const jplan_insn_t *)0;    /* §one-pass — 이 명령의 레코드 */
        if (planned_k != ninsn) {                    /* 이 명령을 처음 본다 (착지 되감기면 레코드를 다시 쓴다) */
            jplan_insn_t *r_ = &g_plan[ninsn];
            r_->ib = fetch15_blk(v, c, ins_ip, r_->bounce, &fpc);
            r_->fetch_valid = g_fetch_valid; r_->fetch_badlin = g_fetch_badlin;
            r_->fl = 0; r_->straddle = 0u; r_->cyc_cum = 0u; r_->cyc_exit_extra = 0u;
            jit_pre_walk(r_->ib, &r_->pre);              /* §pre-walk — 접두는 한 번 (방출기와 페이서가 같이 읽는다) */
            if (g_pace_on) {   /* §pacer — 이 명령의 사이클 (블록 스케줄 순서 그대로) */
                const UINT32 prev = ninsn ? g_plan[ninsn - 1u].cyc_cum : 0u;
                if (prev > JPLAN_CYC_CAP)                    { endr = JEND_ARENA; break; }   /* 출구 표는 UINT16 */
                cpu_timing_desc(r_->ib, r_->pre.p, is32, &r_->td);
                r_->cyc_cum = prev + cpu_timing_run(&r_->td);
                r_->cyc_exit_extra = (UINT8)cpu_timing_exit_extra();
            }
            g_plan_n = ninsn + 1u;
            planned_k = ninsn;
        }
        pr = &g_plan[ninsn];
        ib = pr->ib;
        g_fetch_valid = pr->fetch_valid; g_fetch_badlin = pr->fetch_badlin;
#ifdef JIT_SPEEDTEST
        t_dec += tsc_rdtsc() - _ts;                 /* fetch = decode bucket (both paths) */
#endif

        /* Fused decode+emit (no idec_t): a covered op emits + commits; an op
         * outside the fused set ends the block and the JIT steps it (with
         * its own decode) — exactly as at any block boundary. */
        /* ★§9.8 — 이 명령의 상태: 명령마다 지우는 칸을 지우고 사본을 뜬다 — 되감기 = `g_xs = save_xs` (필드를 안 센다) */
        g_xs.fx = (jit_insn_facts_t){ 0, 0, 0, 0, 0, 0, 0, 0 };
        g_xs.edge_n = 0; g_xs.edge_brsite = JIT_BRSITE_NONE;   /* E 종결자 방출이 세운다 */
        g_xs.spundo = FALSE;                            /* §sp-undo — 이 명령이 되돌림 기록을 남기나 (레시피 6 이 세운다) */
        g_xs.fast_placed = FALSE; g_xs.jf_short = FALSE;
        UINT32 save_len = e.len; const jit_xstate_t save_xs = g_xs;
        UINT8  save_hl  = e.homes_live;                        /* ★homes_live 도 되감기에 딸려 간다 */
#ifdef JIT_SPEEDTEST
        _ts = tsc_rdtsc();
#endif
        /* ★★§facts — 한 명령의 판정은 «값» 이다 (`jit_insn_facts_t`).  `b` 로
         * 옮기는 것은 이 명령을 **지키기로 정한 뒤** 한 번뿐이고(아래 §apply),
         * 되돌리기는 그냥 «안 옮기는 것» 이다.
         * ★전에는 종결 필드 셋을 여기서 손으로 저장하고 롤백 자리 둘에서 복원했다 —
         *   판정이 `b` 를 직접 고치는 부작용이었기 때문이다.  `jit_statics_t` 가
         *   잔류에 대해 없앤 것과 같은 배치이고, 이제 필드를 더해도 롤백은 안 는다. */
        e.fx = &g_xs.fx;                            /* ★2층 — 방출기가 적는다 */
        /* ★§flags-resident — 명령 경계 불변식: 호스트 EFLAGS = 게스트 산술 플래그.  블록 진입(`js` 초기값)과 명령 끝의
         *   단언(아래 루프 꼬리)이 지킨다.  `fl_live` 는 이 명령 «안» 의 지역 사실로만 움직인다. */
        fl_live = 1u;
        if (insn_bridge && g_fam_on && ninsn == 0u) {   /* §perf-cases «블록 진입» — 되돌기 착지(hoff[0]) «앞» 이라 되돌기는 안 센다 */
            UINT32 bl = 0, bs = 0, sv = g_fam_case;
            jit_emit_fam_bridge(&e, &bl, &bs);
            g_fam_case = JFAM_BLK_CASE; jit_fam_patch(&e, bl, bs, dc_mode); g_fam_case = sv;
        }
        g_xlate_hoff[ninsn] = e.len; g_xlate_fpu[ninsn] = g_xs.js.fpu_live;   /* ★블록 안 되돌기 — 명령 k 의 «진입 상태» */
        /* ★명령 경계 — 집은 산다 · 괄호는 닫혀 있다 (방출 계약).  아니면 앞 명령의 결함이다 (보정하지 않는다) */
        if (!e.homes_live || e.host_stack != 0) jit_strict_die("§homes-boundary", "명령 경계에서 집이 죽었거나 괄호가 열려 있다");
        g_jcf_n = 0; g_imp_bad = 0; g_imp_dsp_offblk = 0;   /* §imm-patch · §disp-patch — 이 명령의 상수 필드·판정을 비운다 */
        if (sc_armed) jit_emit_straddle_check(&e, ninsn, sc_off, sc_tb, sc_tn);   /* §straddle-tail — 이 명령 «앞» */
        UINT32 fam_fd = 0xFFFFFFFFu;
        if (insn_bridge) {                          /* §ibridge — 이 명령의 롤백 단위 안, 되돌기 착지(hoff) 뒤 · 고정 모양 호출 하나 */
            int eidx = g_trap_eip_active ? trap_eip_at(c->seg[VM_SEG_CS].selector, ins_ip) : -1;   /* §trap-eip — 타깃 cs:ip 명령이면 (직전 발화) */
            const BOOLEAN bud = jit_budget_bridge_on();
            if (bud || eidx >= 0 || g_fam_on) {
                (void)jem_ibridge_tab[bud][eidx >= 0][g_fam_on ? 1u : 0u](&e, je_exit_v(ninsn, FALSE), (UINT32)(eidx + 1));
                if (g_fam_on) { g_fam_case = 0; fam_fd = g_ibridge_fd_at; }   /* §fam-count — 케이스는 몸을 낸 뒤 */
            }
        }
        /* ★되감기(명령 포기)는 `save_len`(브릿지째).  `body_len`(브릿지 뒤 자리)은 지금 읽는 곳이 없다. */
        UINT32 body_len = e.len;
        int fl = jit_xlate_fused(ib, &pr->pre, dc_mode, &e, b, ninsn, &fl_live, startpg, &g_xs.fx);   /* ★§one-pass — 디코더가 곧장 낸다 */
        if (!pr->fl) {                                 /* §len-after — 길이는 방출이 정한다: 끝 판정 · 걸침 무장 (걸리면 이 명령을 되감는다) */
            jplan_insn_t *r_ = &g_plan[ninsn];
            unsigned end_ = 0u;
            if (fl <= 0)                                       { const int f_ = (int)jit_ilen(ib, is32); if (f_ <= 0) { end_ = JEND_UNCOV; jit_note_break_op(ib); } else fl = 0; }
            else if ((UINT32)fl > (UINT32)r_->fetch_valid)     { end_ = JEND_STRADDLE; *out_fetch_bad = r_->fetch_badlin; }
            else if (ins_ip <= c->seg[VM_SEG_CS].limit && (UINT32)fl > c->seg[VM_SEG_CS].limit - ins_ip + 1u) end_ = JEND_CSLIMIT;
            if (end_) {
                e.len = save_len; g_xs = save_xs; fl_live = 1u; e.homes_live = save_hl; e.overflow = 0; e.fx = (jit_insn_facts_t *)0;
                g_plan_n = ninsn;
                endr = end_;
                break;
            }
            if (fl > 0) {
                r_->fl = fl;
                r_->straddle = (UINT8)((dc_gpa & 0xFFFu) + nbytes + (UINT32)fl > 0x1000u);
                if (r_->straddle && !sc_armed) {      /* §straddle-tail — 꼬리 바이트 검사를 명령 «앞» 에 내고 다시 낸다 */
                    UINT32 hp = 0x1000u - ((dc_gpa & 0xFFFu) + nbytes), j_;
                    sc_tn = (UINT32)fl - hp;
                    for (j_ = 0; j_ < sc_tn; j_++) sc_tb[j_] = ib[hp + j_];
                    sc_off = ins_ip + hp;
                    sc_armed = TRUE;
                    e.len = save_len; g_xs = save_xs; fl_live = 1u; e.homes_live = save_hl; e.overflow = 0; e.fx = (jit_insn_facts_t *)0;
                    continue;
                }
            }
        }
        UINT32 len_rep = e.len;                             /* 이 명령까지의 길이 (지금 읽는 곳이 없다) */
        if (g_ras_on && fl > 0 && !e.overflow) {          /* ★§ras — RET 표시 · CALL 이면 복귀 칸을 받아 민다 */
            const UINT32 rk_ = fam_unk_key(ib);
            g_ras_term_ret = (BOOLEAN)(rk_ == 0xC3u * 8u || rk_ == 0xC2u * 8u);
            if (rk_ == 0xE8u * 8u || rk_ == 0xFFu * 8u + 2u) {
                jit_gl_cell_t *const rc_ = jit_gl_take(&e, b);
                if (rc_) (void)jem_ras_push_tab(&e, (UINT32)(UINTN)rc_);
            }
        }
        if (fam_fd != 0xFFFFFFFFu) {
            if (!g_fam_case) g_fam_case = JFAM_CASES + fam_unk_key(ib);   /* §fam-unk */
            jit_fam_patch(&e, fam_fd, fam_fd, dc_mode);
        }
        e.fx = (jit_insn_facts_t *)0;
        if (fl > 0 && e.overflow)                                  /* §insn-bound — 상한을 지나고도 넘쳤다 = 상한이 틀렸다 */
            jit_strict_die("블록 넘침 (§insn-bound 상한 틀림)", "명령 시작/방출기의 상한 검사가 통과했는데 emit 이 넘쳤다");
        if (fl > 0 && !e.homes_live) jit_strict_die("§homes-boundary", "방출기가 집을 죽인 채 끝났다 (명령 경계에서 집은 산다)");
        /* ★§imm-patch — 방출기가 «변환된 즉치 사용» 을 봤으면(`g_imp_bad`) 이 명령의 자리를 통째로 버린다 — 표에 없는 필드는
         *   바뀌면 재번역이라 느려질 뿐 틀리지 않는다. */
        if (g_xs.js.imp_n != save_xs.js.imp_n && fl > 0)   /* §disp-patch — 생성기가 적은 변위 자리를 디코더 필드로 채운다 */
            jimp_resolve_disp(e.buf, ninsn, save_xs.js.imp_n, g_xs.js.imp_n);
        if (g_xs.js.imp_n != save_xs.js.imp_n && (g_imp_bad || fl <= 0))
            g_xs.js.imp_n = save_xs.js.imp_n;
#ifdef JIT_SPEEDTEST
        t_emit += tsc_rdtsc() - _ts;                /* fused = decode+emit in one pass */
#endif
        if (e.overflow)                             /* §insn-bound — 손 경로도 상한 안이어야 한다 */
            jit_strict_die("블록 넘침 (§insn-bound 상한 틀림)", "손 경로 emit 이 캡을 밟았다");
        if (fl <= 0) {                              /* outside the set (coverage) */
            /* ★슬롯이 이미 찬 상태에서 fused 가 거절했으면 그건 커버리지가 아니다.
             * 오피코드 히스토그램에도 넣지 않는다 — 그 표는 「다음에 fused 로 흡수할
             * 후보」를 고르는 데 쓰이므로, 이미 흡수된 명령이 1위로 올라오면 처방이
             * 통째로 어긋난다. */
            endr = g_xs.jf_short ? JEND_ARENA : JEND_UNCOV;   /* 직접 방출기가 «블록에 안 들어간다» 고 했으면 블록 가득 (되감기 «앞» 에 읽는다) */
            e.len = save_len; g_xs = save_xs; fl_live = 1u; e.homes_live = save_hl;
            break;
        }
        /* ══ ★★§pre-apply — 그림자 정산·IRQ 창은 «이 명령의 바이트» 다 (2026-09-17) ══════════
         *
         * 전에는 §apply(ninsn++·cum) «뒤» 에 냈고 넘침 검사가 없었다.  창(~50 B)이 캡(8 K − 192)을
         * 밟으면 바이트가 잘린 채 `e.overflow` 만 서고, 다음 명령의 롤백이 그 표식을 지우며
         * `e.len` 을 잘린 자리로 되돌려 **잘린 창 위에 꼬리가 붙은 블록**이 커밋됐다 — 실측:
         * Win95 부팅 12 초, `movabs rsi,&g_jit_exit` 가 5 바이트에서 끊기고 flush-8 이 이어져
         * 즉치 속으로 실행이 들어갔다 (memargs 12 칸 상한이 사라져 블록이 캡까지 자라면서 드러났다).
         * ∴ 창을 명령 바이트와 «같은 롤백 단위» 로 — 넘치면 이 명령째 되감고 다음 블록 머리에서
         *   다시 놓는다 (거기서는 캡이 넉넉하다). */
        /* §sp-undo — 기록을 남긴 명령이 여기까지 왔다 = 끝났다: 기록을 지운다 (플래그 불변 · 즉치 스토어).  명령 도중 bail 은
         *   여기 못 닿으므로 기록이 남는다. */
        if (g_xs.spundo) { je_u8(&e, 0xC6); je_u8(&e, 0x04); je_u8(&e, 0x25); je_u32(&e, (UINT32)(UINTN)&g_jit_sp_undo.valid); je_u8(&e, 0); }   /* mov byte [abs32], 0 */
        BOOLEAN was_open   = shadow_open;
        BOOLEAN shadow_end = (BOOLEAN)(was_open && !g_xs.fx.sets_shadow);
        /* ★§shadow-arm — 폴백 무장은 **번역기가** 낸다 (2026-09-10): 「이 명령이 1명령 그림자를 세우나」는
         *   디코더의 사실(`fx`)이고 그 사실을 아는 자리가 여기다.  설정자의 코드 «뒤» — 설정자가 바일하면
         *   여기 못 닿고, 그때는 그 명령을 다시 실행하므로 무장이 없는 것이 옳다.  값만 2 (`settle` 과 같은 인코딩). */
        if (g_xs.fx.sets_shadow)
            je_store_imm_d(&e, 1u, JR_BASE, JIT_SHADOW_OFF, 2u);
        /* ★창을 여는 자리는 **하나** (2층, 2026-09-12): 그림자 명령의 끝과 「이 명령이 창을 연다」
         *   (`fx.opens_window` — IN/OUT·PAUSE)가 같은 기구·같은 지점(`cum[ninsn+1]` 까지 커밋).
         *   계약 ①: 설정자(STI)의 경계에서는 창이 열리면 안 된다 — 블록을 안 끊는 것으로 저절로.
         *   계약 ②: 그 다음 명령 뒤에서는 반드시 열려야 한다 — 여기서 창을 박아 지킨다.
         *   런타임 `int_shadow` 는 폴백이다: 융합이 성립하면 여기서 정산(§shadow-settle)하고, 못 하면
         *   (설정자가 블록의 마지막이 됐거나 그림자 명령이 bail·폴트) 아래 `if (shadow_open)` 이 2 를 세워
         *   교차-블록으로 받는다. */
        /* ★E 종결자(방출기가 `jcc rel32` 를 냈고 rip 은 꼬리가 쓴다)의 정산·창은 **꼬리의 팔마다** 낸다: 여기 내면 폴스루
         *   팔에만 놓이고 taken 팔은 건너뛴다.  (`sti ; jcc` 의 그림자 끝이 그 경우.) */
        if (g_xs.edge_n && g_xs.fx.ends_branch) { tail_settle = shadow_end; tail_window = (BOOLEAN)(shadow_end || g_xs.fx.opens_window); }
        else {
            if (shadow_end)
                jit_emit_shadow_settle(&e);            /* 블록 안에서 소비됐다 (플래그 불변 — 즉치 스토어) */
            /* ★§flat-guard — ES/SS/DS 적재가 FLAT 을 «실제로» 바꿨을 때만 이 명령까지 커밋하고 나간다 (정산 «뒤»:
             *   이 명령이 그림자 명령이면 나가는 길도 그림자가 끝난 상태여야 한다).  플래그 불변. */
            if (g_xs.fx.segw_data && (dc_mode & JIT_MODE_PE) && !(dc_mode & JIT_MODE_VM)) {
                g_flat_next_rip = (g_xlate_rip + nbytes + (UINT32)fl) & ((dc_mode & JIT_MODE_IS32) ? 0xFFFFFFFFu : 0xFFFFu);   /* §flat-hop */
                jit_emit_flat_guard(&e, (UINT8)(g_xs.fx.segw_data - 1u),
                                         (UINT8)(JIT_IS_FLAT(dc_mode) ? 2u : JIT_IS_Z0(dc_mode) ? 1u : JIT_IS_ZD(dc_mode) ? 3u : JIT_IS_EU32(dc_mode) ? 4u : JIT_IS_EU16(dc_mode) ? 5u : 0u), ninsn + 1u, fl_live); }
            /* ★§popf-guard — POPF 가 TF 를 세웠거나 #AC 무장을 바꿨을 때만 이 명령까지 커밋하고 나간다 (창 «앞»: 나가면 드라이버가
             *   TF · 모드 · IRQ 를 다 본다).  CPL3 블록만 AC 를 본다 — 그 밖은 모드 워드에 AC 축이 없다. */
            if (g_xs.fx.popf_guard) {
                g_flat_next_rip = (g_xlate_rip + nbytes + (UINT32)fl) & ((dc_mode & JIT_MODE_IS32) ? 0xFFFFFFFFu : 0xFFFFu);
                jit_emit_popf_guard(&e, (UINT8)(!(dc_mode & JIT_MODE_CPL3) ? 0u : JIT_HAS_AC(dc_mode) ? 2u : 1u), ninsn + 1u, fl_live); }
            if (shadow_end || g_xs.fx.opens_window)
                jit_emit_irq_window(&e, ninsn + 1u, &fl_live);   /* 예약 — 이 명령까지 커밋.  판은 창이 고른다 */
        }
        if (e.overflow)                             /* §insn-bound — 창까지 상한 안이어야 한다 (JIT_INSN_GLUE) */
            jit_strict_die("블록 넘침 (§insn-bound 풀 상한 틀림)", "IRQ 창/그림자 정산이 캡을 밟았다");
        /* ★§apply — 여기서 «처음» 판정이 블록으로 간다.  위의 거절·롤백 갈래는
         * 전부 이 줄 앞에서 `break` 하므로, 되돌릴 것이 없다. */
        b->ends_branch |= g_xs.fx.ends_branch;
        b->no_chain    |= g_xs.fx.no_chain;
        b->mode_dirty  |= g_xs.fx.mode_dirty;             /* ★POPF(AC) 류: 다 돌았으면 모드 재계산 */
        if (g_jit_srchash)                          /* hash consumed bytes (false-SMC probe) */
            for (int j = 0; j < fl && j < 15; j++) { srchash ^= ib[j]; srchash *= 16777619u; }
        ninsn++;
        nbytes += (UINT32)fl;
        g_xlate_cum[ninsn] = (UINT16)nbytes;
        shadow_open = (g_xs.fx.sets_shadow != 0); g_xlate_shadow_open = shadow_open;
        if (shadow_end && g_jit_stats) g_jit_end[JEND_SHADOW]++;
        if (g_xs.fx.ends_soft)             { endr = JEND_SOFT;   break; }  /* 이 명령까지 — rip 은 cum 이 올린다 */
        if (b->ends_branch)           { endr = JEND_BRANCH; break; }  /* branch terminator wrote rip */
        /* ★§flags-resident — 명령 경계 불변식: 명령은 «호스트 EFLAGS = 게스트» 로 끝난다 (방출기가 지킨다).  여기서 보정하지 않고 단언한다 — 죽은 채 끝나는 명령은 그 명령의
         *   결함이다.  마지막 명령(분기·소프트 끝)은 꼬리가 맡는다. */
        if (!fl_live) jit_strict_die("§flags-resident", "명령이 플래그를 죽인 채 끝났다");
        /* §smc-blkcap — 부드러운 상한: 넘으면 이 명령까지 내고 끝낸다 (그림자를 열었으면 다음 명령까지) */
        if (blkcap && e.len - pron > blkcap && !shadow_open) {
            g_sg_blkcap_cuts++; if (sg_blkcap_hot(dc_gpa >> 12)) sg_slowpg_note(dc_gpa >> 12);
            endr = JEND_ARENA;
            break;
        }
    }

#ifdef JIT_SPEEDTEST
    g_jit_cyc_decode += t_dec; g_jit_cyc_emit += t_emit;   /* count even on bail */
#endif
    if (ninsn == 0) {
        if (g_jit_stats) g_jit_end_none++;
        *out_end = (UINT8)endr;
        return NULL; }
    if (g_jit_stats) g_jit_end[endr]++;
    /* Materialize any still-live host arithmetic flags (§2.2/§3).  Mid-block
     * merges already happened before each helper CALL; this catches a trailing
     * flag-writer with no following call. */
#ifdef JIT_SPEEDTEST
    _ts = tsc_rdtsc();
#endif
    e.cap = pron + JIT_BLOCK_CODE_MAX;           /* ★꼬리 자리 (위에서 뗀 JIT_TAIL_RESERVE) */
    /* ── ★블록의 꼬리 = 종결자의 «둘째 자리» (DESIGN-CHAIN §2-c · §7-d · §7-e) ─────────────────────────
     * D 종결자·소프트 끝: merge → x87 내림 → 에필로그 (오늘 그대로).
     * E 종결자(jcc·jmp rel·call rel·loop·jcxz): **팔마다** 같은 꼬리를 낸다 — 방출기는 `jcc rel32` 하나만 냈고(진짜 분기)
     *   두 rip 은 팔이 `mov dword [rip], imm32` 로 쓴다.  팔 = [merge] [x87] [rip] [그림자 정산·IRQ 창] [링크: (집 되올림) (뒤로면
     *   초인종) jmp rel32→STUB] STUB: mov esi,n|EDGEq<<16 ; [reload-8] ; ret.  merge 가 팔마다 «중복» 인 이유: merge(and/or)가
     *   호스트 플래그를 깨므로 분기 «앞» 에 둘 수 없다.  taken 팔의 위치가 그 rel32(`g_xs.edge_brsite`)에 들어간다.
     * 링크 조건: 그림자를 연 채가 아니다 ∧ no_chain 아님 ∧ 엣지 축·드라이버 축 ∧ cap=1 아님.  목표가 «같은 물리 4K 페이지» 일
     *   때만 그 팔이 패치 가능한 `jmp rel32` 다.  뒤로 가는 엣지(목표 ≤ 진입)엔 초인종을 앞에 둔다 (§4-a). */
    jit_link_t lk; __builtin_memset(&lk, 0, sizeof lk);
    /* ★§gl — 칸으로 잇는 조건: 엣지의 링크 조건에서 «엣지 축» 만 뺀 것 + 모드 재계산이 남은 끝이 아님 (`b->mode_dirty` — 칸은 블록의 모드를 안 센다) */
    const BOOLEAN gl_ok = (BOOLEAN)(!shadow_open && !b->no_chain && !b->mode_dirty && g_jit_driver_now
                                    && not_step && !e.overflow);
    BOOLEAN gl_used = FALSE;
    /* ★§soft-edge (2026-09-27, 사용자 지적) — 블록이 «명령 경계에서 그냥 끊긴» 끝(바이트 캡 · SMC 줄 예산 · 다음 명령의 페이지
     *   걸침)은 다음 rip 이 번역 시점의 상수이고 경계에서 할 일이 없다 — 무조건 팔 하나짜리 E 종결자와 같다.  전에는
     *   `mov esi,ninsn ; ret` 로 매번 드라이버에 돌아가 rip 을 전진시켰다.  이제 팔이 rip 을 쓰고(16 비트 코드면 하위 16 만 —
     *   `jit_advance_rip` 과 같은 규칙) 같은 페이지면 링크 가능한 `jmp rel32` 를 낸다.  rip 을 팔이 썼으므로 `ends_branch`.
     *   경계에 할 일이 있는 끝(연성끝 · shadow · CS 한계)과 다른 페이지로 가는 끝(링크 불가)은 제외. */
    BOOLEAN soft_edge = (BOOLEAN)((endr == JEND_ARENA || endr == JEND_LINES || endr == JEND_STRADDLE) && !b->ends_branch);
    if (soft_edge) {
        UINT32 nx = g_xlate_rip + nbytes;
        g_xs.edge_n = 1u; g_xs.edge_brsite = JIT_BRSITE_NONE;
        g_xs.edge_tk = is32 ? nx : (nx & 0xFFFFu);
        b->ends_branch = 1u;
        b->soft_edge = 1u;
    }
    if (!(g_xs.edge_n && (endr == JEND_BRANCH || soft_edge))) {
        if (g_xs.edge_brsite != JIT_BRSITE_NONE && endr == JEND_BRANCH)          /* 분기 자리를 남겼는데 엣지를 안 적었다 → rip 을 아무도 안 쓴다 */
            jit_strict_die("종결자 꼬리", "분기 자리(JLINK_TC_BRANCH_SITE)가 있는데 종결자 방출이 jit_edge_note 를 안 불렀다");
        jb_flush_flags(&e, &fl_live);
        if (g_xs.term_store) je_clear_selfmod(&e);   /* §term-smc */
        /* ★§x87-always — x87 은 블록 끝에서 안 내린다 (창 안에서 늘 얹혀 있다). */
        /* ★§gl — 종결자가 rip 을 값으로 쓴 끝(간접 ret·jmp/call r/m · far/int/iret)은 칸으로 잇는다 */
        if (!(gl_ok && endr == JEND_BRANCH && b->ends_branch && jit_emit_gl(&e, b, ninsn, jit_gl_cyc(ninsn, TRUE)))) {
            je_exit_value_t(&e, ninsn, (BOOLEAN)b->ends_branch);   /* mov esi,ninsn (§pacer: 종결자가 rip 을 썼으면 «뛴» 출구) */
            je_exit_to_c(&e, (BOOLEAN)e.homes_live);  /* [reload-8]; ret  (블록 ABI) */
        }
    } else {
        BOOLEAN linkable = (BOOLEAN)(!shadow_open && !b->no_chain && g_jit_edge_on && g_jit_driver_now
                                     && not_step && !e.overflow);
        unsigned nfl = (g_xs.edge_n == 2u) ? 2u : 1u, q;
        UINT32 tgt[2]; tgt[0] = (g_xs.edge_n == 2u) ? g_xs.edge_ft : g_xs.edge_tk; tgt[1] = g_xs.edge_tk;
        UINT32 kind[2] = { JIT_RET_KIND_EDGE0, JIT_RET_KIND_EDGE1 };
        UINT32 same[2] = { 0, 0 };
        UINT8  fl0 = fl_live; UINT8 homes0 = e.homes_live; UINT32 stub_at[2], jsite[2]; unsigned ne = 0;
        if (nfl == 2u && g_xs.edge_brsite == JIT_BRSITE_NONE)
            jit_strict_die("종결자 꼬리", "조건 종결자인데 조각이 `jcc rel32` 자리를 안 남겼다 (JLINK_TC_BRANCH_SITE)");
        if (linkable) for (q = 0; q < nfl; q++) {
            /* ★같은 «선형/물리» 4K 페이지 판정은 gpa 의 페이지 오프셋으로 (§2-a): rip 페이지가 아니다 — CS.base 가 4K 정렬이
             *   아니면(리얼·V86: seg<<4) rip 페이지와 선형 페이지가 어긋난다.  16 비트 감김은 델타가 커져 저절로 걸러진다. */
            INT64 pos = (INT64)(dc_gpa & 0xFFFu) + (INT64)(INT32)(tgt[q] - g_xlate_rip);
            same[q] = (pos >= 0 && pos < 0x1000);
        }
        for (q = 0; q < nfl; q++) {
            if (q == 1u) {                                                          /* TK 팔 — 방출된 `jcc rel32` 가 여기로 */
                UINT32 rel = e.len - (g_xs.edge_brsite + 4u);
                e.buf[g_xs.edge_brsite] = (UINT8)rel; e.buf[g_xs.edge_brsite+1] = (UINT8)(rel>>8); e.buf[g_xs.edge_brsite+2] = (UINT8)(rel>>16); e.buf[g_xs.edge_brsite+3] = (UINT8)(rel>>24);
            }
            fl_live = fl0; e.homes_live = homes0;                              /* 팔마다 분기 시점의 상태에서 시작한다 */
            /* ★§flags-resident — 링크될 수 있는 팔은 플래그를 «산 채로» 다음 블록에 넘긴다 (진입 계약).  C 로만 가는 팔과
             *   뒤 일이 플래그를 깨는 팔(x87 내림 · 그림자 정산 · IRQ 창)만 앞에서 파일로 내린다 — 나머지는 STUB 에서.
             * ★§gl — 다른 페이지로 가는 팔은 칸으로 잇는다 (블록당 칸 하나 — 첫 팔만).  칸이 빗나가면 자기 이탈값으로 나가니 STUB 이 없다.
             * ★§pacer — 링크되면 C·드라이버를 안 지난다: 이 팔이 블록 값을 스스로 청구한다 (덤은 «뛴» 팔에만 — 조건 종결자의 taken 팔 ·
             *   팔 하나짜리 무조건 이동).  «뒤로 가는» 엣지에서만 한도를 본다 (사용자 2026-10-09 — 검사 분기는 BTB 예산이다). */
            const BOOLEAN taken_arm = (BOOLEAN)(nfl == 2u ? q == 1u : !soft_edge);
            const unsigned rk = (g_xs.edge_brsite != JIT_BRSITE_NONE || (soft_edge && is32)) ? 1u : soft_edge ? 2u : 0u;
            jit_gl_cell_t *const cell = (!same[q] && gl_ok && !gl_used) ? jit_gl_take(&e, b) : (jit_gl_cell_t *)0;
            const BOOLEAN back = (BOOLEAN)(tgt[q] <= g_xlate_rip);
            const UINT32 arm_cyc = (same[q] && g_pace_on && ninsn && jit_pace_plan_ok(ninsn)) ? jit_pace_after(ninsn - 1u, taken_arm) : 0u;
            (void)jem_tail_arm_tab[same[q] ? 1u : 0u][cell ? 1u : 0u][rk][JEM_PC][back ? 1u : 0u](&e, &fl_live,
                (UINT8)(!same[q] || tail_settle || tail_window), tgt[q], (UINT8)g_xs.term_store, (UINT8)tail_settle, (UINT8)tail_window,
                je_exit_v(ninsn, FALSE), (UINT32)(UINTN)cell, cell ? jit_gl_cyc(ninsn, taken_arm) : 0u, ninsn, arm_cyc,
                je_exit_v(same[q] ? JIT_RET(ninsn, kind[q]) : ninsn, taken_arm), &jsite[q], &stub_at[q]);
            if (cell) { gl_used = TRUE; continue; }
            if (same[q]) {
                lk.edge_off[q] = (UINT16)jsite[q];                                  /* ★엣지 번호 = 팔 번호 q (이탈 종류 EDGEq 와 같은 축) — 없는 팔은 off 0 */
                lk.edge_rip[q] = tgt[q];
                lk.edge_stub[q] = (UINT16)stub_at[q]; ne++;
            } else jsite[q] = 0;
        }
        lk.nedge = linkable ? (UINT8)nfl : 0u;                                      /* 팔 수 — 링크 가능한 팔은 edge_off ≠ 0 */
        if (g_jit_stats && ne) g_jit_edge_blocks++;
    }
    if (g_xs.js.ibx_n) jit_emit_inblock_exits(&e, g_xs.js.ibx_n);   /* ★블록 안 되돌기의 공유 나가는 팔 (꼬리 뒤 — 어느 길도 여기로 안 떨어진다) */
#ifdef JIT_SPEEDTEST
    g_jit_cyc_emit += tsc_rdtsc() - _ts;          /* trailing flush/epilogue = emit */
#endif
    if (e.overflow) { *out_end = JEND_ARENA; return NULL; }   /* arena tail too small: skip   */

#ifdef JIT_SPEEDTEST
    _ts = tsc_rdtsc();
#endif
    /* §exact-bytes — 원본을 코드 «뒤» 에 붙여 한 덩어리로 잡는다.  아레나가 이미 크기별
     * 회수를 하므로 별도 자료구조도 수명 관리도 필요 없다 — 블록이 죽으면 같이 죽는다. */
    UINT32 srcn = (nbytes <= JIT_MAX_LINES * 128u) ? nbytes : 0u;   /* 게스트 폭 ≤ 라인 예산 */
    UINT32 fpsn = (UINT32)g_xs.js.fps_n * (UINT32)sizeof(jit_fpsite_t);   /* §x87-silicon-trap 표 */
    UINT32 impn = (UINT32)g_xs.js.imp_n * (UINT32)sizeof(jit_impsite_t);   /* §imm-patch 자리표 */
    UINT32 cumn = ((UINT32)ninsn + 1u) * (UINT32)sizeof(UINT16);      /* cum 트레일러 — 정확성 (rip 전진) */
    /* ★§pacer — 출구 사이클 표는 cum 바로 뒤 (같은 크기).  `cumn` 이 둘을 함께 센다 — 뒤 표들의 오프셋이 `jit_block_cumtab_bytes` 와 같게. */
    /* ★표는 페이서가 켜지면 «늘» 둔다 — 스텁 출구가 표 유무를 분기로 보지 않는다.  명령 레코드가 모자라면 0 으로 채운다. */
    BOOLEAN pace_tab = (BOOLEAN)(g_pace_on != 0u);
    if (pace_tab && !jit_pace_fill(ninsn, (BOOLEAN)(b->ends_branch && !b->soft_edge)))
        __builtin_memset(g_xlate_cyc, 0, ((UINT32)ninsn + 1u) * sizeof(UINT16));
    UINT32 cum1 = cumn;
    if (pace_tab) cumn *= 2u;
    UINT8 cls;
    /* ★★§res-crash-probe (임시, 2026-09-15) — 크기 클래스 상한 초과.  `jit_size_class` 가
     *   need>8192 를 조용히 8192 클래스로 접어, 아래 memcpy 셋이 need 바이트를 8192 영역에
     *   넘겨 쓴다 (잔류가 e.len 을 키워 이 경계를 밟는다).  확정용 계측. */
    /* ★★영역 = 코드 + 원본 트레일러 + cum + fps 표.  맨 클래스(12288)가 그 최대(8192+1024+2050+192)를
     *   덮지만(static_assert), 안전을 위해 넘치면 «버릴 수 있는» 원본 트레일러부터 뗀다 (SMC 정밀도용일
     *   뿐; cum·fps 는 정확성이라 못 뗀다).  그러고도 넘으면 애초에 도달 불가지만 코드만 담는다. */
    {
        /* ★§straddle-tail — `tail_pg` 는 SMC 의 범위 판정(`jit_block_covers`)·원본 바이트(`jit_block_src_gpa`)가 쓴다 —
         *   번역 때 fetch15 가 읽은 그 페이지. */
        g_xlate_straddle = 0; g_xlate_tail_pg = 0;
        if ((dc_gpa & 0xFFFu) + nbytes > 0x1000u) {
            UINT32 lin2 = ((UINT32)(c->seg[VM_SEG_CS].base + g_xlate_rip) & ~0xFFFu) + 0x1000u, pa2;
            if (!xlate(c, lin2, 1, &pa2)) return NULL;               /* fetch15 가 읽은 페이지다 — 못 읽으면 JEND_STRADDLE 이 먼저 끊었다 */
            g_xlate_straddle = 1; g_xlate_tail_pg = pa2 & ~0xFFFu;
        }
    }
    UINT32 lkn  = (UINT32)sizeof(jit_link_t) + (g_stub_base ? 4u + (UINT32)g_xs.js.sts_n * (UINT32)sizeof(jit_stssite_t) : 0u)   /* §stub2 — 자리 표는 링크 트레일러 뒤 */
                + 4u + (UINT32)g_xs.js.prc_n * (UINT32)sizeof(jit_prcsite_t);   /* §prc-k — proc 호출 자리 표는 맨 끝 */
    if (e.len + srcn + cumn + fpsn + impn + lkn > g_jit_class_bytes[JIT_NCLASS - 1]) {   /* e.len = 머리 + 몸 */
        srcn = 0; impn = 0;                       /* 원본이 없으면 즉치 자리표도 뜻이 없다 */
        if (e.len + cumn + fpsn + lkn > g_jit_class_bytes[JIT_NCLASS - 1]) fpsn = 0;   /* 도달 불가 — 방어 (static_assert) */
    }
    if (icnt_at) { const UINT32 n_ = ninsn; __builtin_memcpy(e.buf + icnt_at, &n_, 4); }   /* §icnt — 머리의 N */
    UINT8 *code;
    /* ★§trl-split — 트레일러 (원본 · cum · 출구 사이클 · fps · 즉치 · 링크 · 자리표) 를 «평행 링» 의 같은 오프셋에 두고 코드 링은
     *   max(코드, 트레일러) 만 커밋한다 → 뜨거운 코드 줄에 데이터가 안 섞인다 (W1 뜨거운 블록 줄의 14 % 가 트레일러였다).
     *   W1 (Win98 탐색기) 4 쌍: i-캐시 채움 −12 % · 호스트 사이클/장부 −4.5 % (2026-11-12).  같은 오프셋이라 링의 수명 (돌아 죽이기) 이
     *   그대로 따라온다.  x87 자리 표는 코드가 rel24 로 짚어 안 나눈다.  JIT_TRLSPLIT=0 이 대조군. */
    const BOOLEAN split_ = (BOOLEAN)(g_trl_on && ring_at && fpsn == 0);
    if (ring_at) { code = ring_at; cls = 0xFFu;
                   { const UINT32 tl_ = srcn + cumn + fpsn + impn + lkn; jit_ring_commit(split_ ? (e.len > tl_ ? e.len : tl_) : e.len + tl_, b); } }   /* §code-ring · §ring-direct — 머리 · 몸은 이미 제자리 */
    else {
        code = jit_code_alloc(e.len + srcn + cumn + fpsn + impn + lkn, &cls);  /* free-list reuse or tail carve  */
        __builtin_memcpy(code, scratch, e.len);
    }
    g_jit_bytes_emit += e.len;
    UINT8 *const trl_ = split_ ? g_trl_ring + (code - g_jit_ring) : code + e.len;   /* §trl-split — 트레일러 바닥 */
    if (srcn) {                                   /* §exact-bytes — 게스트 페이지에서 곧장 (§9.3): 시작 페이지 몫 · 걸친 꼬리 몫 */
        const UINT32 head = 0x1000u - (dc_gpa & 0xFFFu);
        jit_src_fill(trl_, dc_gpa, srcn < head ? srcn : head);
        if (srcn > head) jit_src_fill(trl_ + head, g_xlate_tail_pg, srcn - head);
    }
    __builtin_memcpy(trl_ + srcn, g_xlate_cum, cum1);            /* cum — 블록 구조체 밖 (2026-09-17) */
    if (pace_tab) __builtin_memcpy(trl_ + srcn + cum1, g_xlate_cyc, cum1);   /* §pacer — 출구 사이클 */
    if (fpsn) { UINT32 q_;
                __builtin_memcpy(trl_ + srcn + cumn, g_fps, fpsn);
                for (q_ = 0; q_ < g_xs.js.fps_n; q_++) if (g_fps[q_].xmem) {          /* §x87-land — 자리 꼬리 nop8 의 rel24 = 이 줄 (nop8 끝 기준) */
                    UINT8 *nend_ = code + g_fps[q_].off - ((g_fps[q_].xwf & 0x80u) ? 0u : 1u);
                    const INT64 rel_ = (INT64)(UINTN)(trl_ + srcn + cumn + q_ * sizeof(jit_fpsite_t)) - (INT64)(UINTN)nend_;
                    if (rel_ < -0x800000ll || rel_ > 0x7FFFFFll) jit_strict_die("§x87-land", "fp-site 줄이 rel24 밖이다");
                    nend_[-3] = (UINT8)rel_; nend_[-2] = (UINT8)(rel_ >> 8); nend_[-1] = (UINT8)(rel_ >> 16); } }
    if (impn) __builtin_memcpy(trl_ + srcn + cumn + fpsn, g_imp, impn);   /* §imm-patch */
    __builtin_memcpy(trl_ + srcn + cumn + fpsn + impn, &lk, sizeof lk);
    for (UINT32 q_ = 0; q_ < g_xs.js.prc_n; q_++) {                               /* §opcall — proc `call rel32` 재배치 */
        UINT8 *at_ = code + g_prc[q_].off;
        const INT64 rel_ = (INT64)(UINTN)g_prc[q_].to - (INT64)(UINTN)(at_ + 4);
        if (rel_ != (INT64)(INT32)rel_ || at_[-1] != 0xE8u) {
            serial_printf("[jit] §opcall 재배치 실패: 자리 #%u/%u off=%x at=%lx → %lx (rel %lx) · 앞 바이트 %02x · 블록 gpa=%x code=%lx 링=%u len=%u\n",
                          (UINT64)q_, (UINT64)g_xs.js.prc_n, (UINT64)g_prc[q_].off, (UINT64)(UINTN)at_, (UINT64)(UINTN)g_prc[q_].to, (UINT64)rel_,
                          (UINT64)at_[-1], (UINT64)dc_gpa, (UINT64)(UINTN)code, (UINT64)(ring_at != 0), (UINT64)e.len);
            jit_strict_die("§opcall", "proc call rel32 재배치 — 거리 밖이거나 자리가 call 이 아니다");
        }
        __builtin_memcpy(at_, &(INT32){ (INT32)rel_ }, 4);
    }
    {   UINT8 *tp = trl_ + srcn + cumn + fpsn + impn + sizeof lk;
        if (g_stub_base) {                                                  /* §stub2 — rel32 재배치 · 자리 표 */
            const UINT16 n_ = g_xs.js.sts_n;
            jit_sts_relocate(code, n_);
            if (g_jst_fire) jit_stub_fire_report();
            __builtin_memcpy(tp, &n_, 2); tp[2] = 0; tp[3] = 0;
            if (n_) __builtin_memcpy(tp + 4, g_sts, (size_t)n_ * sizeof(jit_stssite_t));
            tp += 4u + (UINT32)n_ * (UINT32)sizeof(jit_stssite_t);
        }
        {   const UINT16 n_ = g_xs.js.prc_n;                                     /* §prc-k — 반환 주소(fn 기준, 머리 포함) → k · 오프셋 순 */
            __builtin_memcpy(tp, &n_, 2); tp[2] = 0; tp[3] = 0;
            for (UINT32 q_ = 0; q_ < n_; q_++) {
                const jit_prcsite_t s_ = { (UINT16)(g_prc[q_].off + 4u), (UINT16)g_prc[q_].k };
                __builtin_memcpy(tp + 4u + q_ * sizeof s_, &s_, sizeof s_);
            } }
    }
#ifdef JIT_SPEEDTEST
    g_jit_cyc_place += tsc_rdtsc() - _ts;         /* alloc + memcpy = place         */
#endif
    jit_fn fn = (jit_fn)(void *)code;
    b->code_len = (UINT16)e.len;                  /* slot now owns this region      */
    b->src_len  = (UINT16)srcn;
    b->nfps     = g_xs.js.fps_n;
    b->nimp     = impn ? g_xs.js.imp_n : 0u;
    b->code_cls = cls;
    b->trl_split = split_;
    b->cyc_off  = pace_tab ? (UINT32)((trl_ + srcn + cum1) - code) : 0u;   /* §trl-split — 평행 링이면 그 거리 (위쪽 4 GB 안 — 링 붙일 때 보장) */

    b->src_hash = srchash;                         /* false-SMC probe (JIT_STATS)     */
    *out_ninsn  = ninsn;
    *out_nbytes = nbytes;
    return fn;
}

/* Short name for a block-breaker histogram bin (jit_break_name): the high-value
 * coverage candidates (Group E = the custom decoder's remainder, plus Zydis-only string/
 * far/x87/0F).  NULL ⇒ caller prints raw hex. */
static const char *jit_break_name(UINT32 idx)
{
    switch (idx) {
    /* string ops (almost always REP — Zydis-only, outside the custom fast decoder) */
    case 0xA4: return "MOVSB"; case 0xA5: return "MOVS";
    case 0xA6: return "CMPSB"; case 0xA7: return "CMPS";
    case 0xAA: return "STOSB"; case 0xAB: return "STOS";
    case 0xAC: return "LODSB"; case 0xAD: return "LODS";
    case 0xAE: return "SCASB"; case 0xAF: return "SCAS";
    case 0x6C: return "INSB";  case 0x6D: return "INS";
    case 0x6E: return "OUTSB"; case 0x6F: return "OUTS";
    /* segment loads (Group E) */
    case 0x8E: return "MOV Sr,rm"; case 0x8C: return "MOV rm,Sr";
    case 0x06: return "PUSH ES"; case 0x07: return "POP ES"; case 0x0E: return "PUSH CS";
    case 0x16: return "PUSH SS"; case 0x17: return "POP SS";
    case 0x1E: return "PUSH DS"; case 0x1F: return "POP DS";
    /* control transfer (Group E / Zydis-only far) */
    case 0xCD: return "INT"; case 0xCC: return "INT3"; case 0xCE: return "INTO";
    case 0xCF: return "IRET"; case 0x9A: return "CALLF"; case 0xEA: return "JMPF";
    case 0xCB: return "RETF"; case 0xCA: return "RETF imm"; case 0xFF: return "FF/grp(far?)";
    /* flags / halt (Group E) */
    case 0x9C: return "PUSHF"; case 0x9D: return "POPF";
    case 0xFA: return "CLI"; case 0xFB: return "STI"; case 0xF4: return "HLT";
    /* x87 (Zydis-only) */
    case 0xD8: case 0xD9: case 0xDA: case 0xDB:
    case 0xDC: case 0xDD: case 0xDE: case 0xDF: return "x87";
    case 0x9B: return "FWAIT";
    /* 0F two-byte */
    case 256+0xA4: return "SHLD"; case 256+0xAC: return "SHRD";
    case 256+0xB2: return "LSS"; case 256+0xB4: return "LFS"; case 256+0xB5: return "LGS";
    case 256+0xA0: return "PUSH FS"; case 256+0xA1: return "POP FS";
    case 256+0xA8: return "PUSH GS"; case 256+0xA9: return "POP GS";
    case 256+0xA2: return "CPUID"; case 256+0x31: return "RDTSC";
    case 256+0x00: return "0F00/grp"; case 256+0x01: return "0F01/grp";
    default: return NULL;
    }
}

/* Throttled stats line so a run shows the native layer is actually carrying work.
 * Default SILENT (the streaming line is noise for a clean by-eye run) — arm with
 * the JIT_STATS env when you want it.
 *
 * ★주기가 노브다: `JIT_STATS=<N>` = N 백만 JIT 실행 명령마다 (값 없거나 0 이면 1).
 * 옛 동작은 1M 고정이었는데, 이 엔진이 초당 1,000만 명령을 도는 축에서는 그게
 * **초당 10회 × 회당 3~12줄 = 초당 50줄** 이라 화면이 통째로 잠긴다(실측
 * 2026-08-24, koumei-cirrus: 45 초에 [jit] 2,379 줄).  값을 무시하던 노브라
 * `JIT_STATS=10` 이 「10 번에 한 번」으로 읽히기를 기대한 사용자가 그대로 물렸다. */
static void jit_dump_block(const jit_block_t *b)
{
    const UINT8 *p = (const UINT8 *)(const void *)b->fn;
    UINT32 n = b->code_len, i;
    serial_printf("[jit-dump] gpa=%x mode=%x ninsn=%u nbytes=%u code=%u B\n",
                  (UINT64)b->tag, (UINT64)b->mode, (UINT64)b->ninsn, (UINT64)b->nbytes, (UINT64)n);
    for (i = 0; i < n; i += 32) {
        char line[32 * 2 + 1]; UINT32 j;
        for (j = 0; j < 32 && i + j < n; j++) {
            static const char hx[] = "0123456789abcdef";
            line[2 * j] = hx[p[i + j] >> 4]; line[2 * j + 1] = hx[p[i + j] & 15]; }
        line[2 * j] = 0;
        serial_printf("[jit-dump] %s\n", line);
    }
    if (b->src_len) {                                 /* 원본 게스트 바이트 (§exact-inval 트레일러) — `ndisasm -b16` 으로 읽는다 */
        const UINT8 *sp_ = p + n; char line[64 * 2 + 1]; UINT32 j;
        for (j = 0; j < 64 && j < b->src_len; j++) {
            static const char hx[] = "0123456789abcdef";
            line[2 * j] = hx[sp_[j] >> 4]; line[2 * j + 1] = hx[sp_[j] & 15]; }
        line[2 * j] = 0;
        serial_printf("[jit-dump] src(%u B): %s\n", (UINT64)b->src_len, line);
    }
}

/* §mem-stat — 창(1M JIT 명령)마다 한 줄.  비율의 분모 = 잔류 접근(빠른 + 느린).  비잔류·x87 입구는 수만. */
static void mem_stat_report(void)
{
    static UINT64 pf[2], pw[2][MS_N], px87, pnr[3];
    UINT64 f[2], wsum[2] = { 0, 0 }, tot, slow, d[MS_N];
    char buf[640]; int o = 0;
    for (int k = 0; k < 2; k++) { f[k] = g_ms_fast[k] - pf[k]; pf[k] = g_ms_fast[k]; }
    for (int i = 0; i < MS_N; i++) {
        d[i] = 0;
        for (int k = 0; k < 2; k++) { UINT64 v = g_ms_why[k][i] - pw[k][i]; pw[k][i] = g_ms_why[k][i]; d[i] += v; wsum[k] += v; }
    }
    slow = wsum[0] + wsum[1]; tot = f[0] + f[1] + slow;
    {   /* §strtok-why */
        extern UINT64 g_strtok_why[11]; extern UINT32 g_strtok_last_gpa;
        static UINT64 pv[11]; UINT64 dv[11];
        for (int i = 0; i < 11; i++) { dv[i] = g_strtok_why[i] - pv[i]; pv[i] = g_strtok_why[i]; }
        serial_printf("[mem] §strtok-why 런 %lu · 진단 %lu wwatch준비 %lu seg %lu n0 %lu AC %lu probe/걸침 %lu mmio불허 %lu wwatch %lu pwatch %lu 호스트없음 %lu (마지막 gpa %x)\n",
                      dv[0], dv[1], dv[2], dv[3], dv[4], dv[5], dv[6], dv[7], dv[8], dv[9], dv[10], (UINT64)g_strtok_last_gpa);
    }
    {   /* §movs-len — REP MOVS 길이 분포 (창 델타) */
        extern UINT64 g_movs_hist[2][16], g_movs_esz[4];
        static UINT64 ph[2][16], pe[4];
        for (int r = 0; r < 2; r++) {
            char lb[512]; int lo = 0; UINT64 t = 0, d[16];
            for (int k = 0; k < 16; k++) { d[k] = g_movs_hist[r][k] - ph[r][k]; ph[r][k] = g_movs_hist[r][k]; t += d[k]; }
            if (!t) continue;
            for (int k = 0; k < 16; k++) if (d[k])
                lo += snprintf(lb + lo, sizeof lb - (size_t)lo, " %s%lu:%lu.%lu%%", k == 15 ? ">" : "≤", k ? (k == 15 ? 8192ul : 1ul << (k - 1)) : 0ul,
                               (unsigned long)(d[k] * 100 / t), (unsigned long)((d[k] * 1000 / t) % 10));
            serial_printf("[mem] §movs-len %s %lu 회 (바이트):%s\n", r ? "옮김" : "요청", (unsigned long)t, lb);
        }
        UINT64 de[4]; for (int k = 0; k < 4; k++) { de[k] = g_movs_esz[k] - pe[k]; pe[k] = g_movs_esz[k]; }
        if (de[0] | de[1] | de[2] | de[3]) serial_printf("[mem] §movs-len 폭 b %lu · w %lu · d %lu · q %lu\n",
                                                         (unsigned long)de[0], (unsigned long)de[1], (unsigned long)de[2], (unsigned long)de[3]);
    }
    if (!tot) { serial_printf("[mem] 접근 0\n"); return; }
    o += snprintf(buf + o, sizeof buf - (size_t)o, "[mem] 접근 %lu.%luM (R %lu%% W %lu%%) · slow %lu.%02lu%% =",
                  (unsigned long)(tot / 1000000ull), (unsigned long)((tot / 100000ull) % 10ull),
                  (unsigned long)((f[0] + wsum[0]) * 100ull / tot), (unsigned long)((f[1] + wsum[1]) * 100ull / tot),
                  (unsigned long)(slow * 100ull / tot), (unsigned long)((slow * 10000ull / tot) % 100ull));
    for (int i = 1; i < MS_N; i++) {                       /* MS_TAG(0) 은 C 입구가 다 갈랐다 — 0 이어야 한다 */
        if (!d[i]) continue;
        o += snprintf(buf + o, sizeof buf - (size_t)o, " %s %lu.%02lu", g_ms_name[i],
                      (unsigned long)(d[i] * 100ull / tot), (unsigned long)((d[i] * 10000ull / tot) % 100ull));
    }
    if (d[MS_DEV]) {                                       /* 장치/ROM — 어디: 64K 프레임 상위 셋 (R/W) */
        for (int k = 0; k < 3; k++) {
            int best = -1; UINT64 bn = 0;
            for (int i = 0; i < MS_FRAMES; i++) { UINT64 v = g_ms_dev[i].n[0] + g_ms_dev[i].n[1]; if (v > bn) { bn = v; best = i; } }
            if (best < 0) break;
            o += snprintf(buf + o, sizeof buf - (size_t)o, "%s%X0000 R%lu W%lu", k ? " " : " [", (unsigned)g_ms_dev[best].frame,
                          (unsigned long)g_ms_dev[best].n[0], (unsigned long)g_ms_dev[best].n[1]);
            g_ms_dev[best].n[0] = g_ms_dev[best].n[1] = 0;
        }
        o += snprintf(buf + o, sizeof buf - (size_t)o, "]");
        {   extern const char *vga_a0000_state_str(void);
            o += snprintf(buf + o, sizeof buf - (size_t)o, " (%s)", vga_a0000_state_str()); }
        for (int i = 0; i < MS_FRAMES; i++) g_ms_dev[i].n[0] = g_ms_dev[i].n[1] = 0;
    }
    {   static UINT64 pdf[2];
        UINT64 r = g_ms_devfirst[0] - pdf[0], w = g_ms_devfirst[1] - pdf[1];
        pdf[0] = g_ms_devfirst[0]; pdf[1] = g_ms_devfirst[1];
        if (r | w) o += snprintf(buf + o, sizeof buf - (size_t)o, " · 장치첫길 R%lu W%lu", (unsigned long)r, (unsigned long)w); }
    if (d[MS_TAG]) o += snprintf(buf + o, sizeof buf - (size_t)o, " ★tag미분류 %lu", (unsigned long)d[MS_TAG]);
    {   /* TLB 비우기 (창 델타) — 미스(빈)의 원인이 비우기인지, 미스(충돌)이면 크기/사상 문제인지 */
        extern UINT64 g_tlb_flush_n_all, g_tlb_flush_n_gpa, g_tlb_flush_n_range;
        static UINT64 pa, pg_, pr;
        UINT64 fa = g_tlb_flush_n_all - pa, fg = g_tlb_flush_n_gpa - pg_, fr = g_tlb_flush_n_range - pr;
        pa = g_tlb_flush_n_all; pg_ = g_tlb_flush_n_gpa; pr = g_tlb_flush_n_range;
        if (fa || fg || fr) o += snprintf(buf + o, sizeof buf - (size_t)o, " · 비우기 전체 %lu/gpa %lu/범위 %lu", (unsigned long)fa, (unsigned long)fg, (unsigned long)fr);
    }
    {   /* §tlb-victim — 별칭 미스 중 «싼 미스» 로 바뀐 수 (창 델타).  충돌 미스는 여기 잡히면 페이지 워크를 안 한다 */
        extern UINT64 g_tlb_victim_hits, g_tlb_victim_puts;
        static UINT64 pvh, pvp;
        UINT64 vh = g_tlb_victim_hits - pvh, vp = g_tlb_victim_puts - pvp; pvh = g_tlb_victim_hits; pvp = g_tlb_victim_puts;
        if (vh || vp) o += snprintf(buf + o, sizeof buf - (size_t)o, " · victim 적중 %lu/축출 %lu", (unsigned long)vh, (unsigned long)vp);
    }
    {   static UINT64 pfn[2];
        UINT64 x = g_x87_ptr_slow - px87; px87 = g_x87_ptr_slow;
        UINT64 nr = (g_slow_mem[0] + g_slow_mem[1] + g_slow_mem[2]) - (pnr[0] + pnr[1] + pnr[2]);
        UINT64 nf = (g_ms_fast_nr[0] + g_ms_fast_nr[1]) - (pfn[0] + pfn[1]);
        pnr[0] = g_slow_mem[0]; pnr[1] = g_slow_mem[1]; pnr[2] = g_slow_mem[2]; pfn[0] = g_ms_fast_nr[0]; pfn[1] = g_ms_fast_nr[1];
        if (nr || nf) o += snprintf(buf + o, sizeof buf - (size_t)o, " · 비잔류 %lu/%lu slow", (unsigned long)nr, (unsigned long)(nr + nf));
        if (x)        o += snprintf(buf + o, sizeof buf - (size_t)o, " · x87 slow %lu", (unsigned long)x);
    }
    serial_printf("%s\n", buf);
}
/* §jit-stats-timer — 대상마다 자기 주기(초)로 찍는다.  BSP 타이머(1 s)라 vCPU 스레드에서 돈다 — 계수기의
 * 단일 작성자와 같은 스레드.  ★숫자는 «창 델타» 이고, 창은 그 «대상» 의 지난 보고부터다 (대상마다 따로). */
static void jit_stats_emit(const BOOLEAN *due);
static void jit_stats_timer(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    UINT64 now = tsc_to_us(tsc_now());
    BOOLEAN due[JST_N];
    for (int i = 0; i < JST_N; i++) {
        due[i] = FALSE;
        if (!g_jst[i].on || !jst_jit_periodic(i)) continue;
        if (!g_jst[i].next_us) { g_jst[i].next_us = now + g_jst[i].period_us; continue; }   /* 첫 창은 기준점만 */
        if (now >= g_jst[i].next_us) { due[i] = TRUE; g_jst[i].next_us = now + g_jst[i].period_us; }
    }
    jit_stats_emit(due);
}
/* §perf-phase — 게스트가 국면 경계에서 부른다 (디버그 포트 PERF_PHASE, docs/cpu/DESIGN-PERF-CASES.md §3.3).
 *   켜진 대상 전부를 «지금» 찍는다 — 창은 그 대상의 지난 보고부터이므로, 국면 앞뒤에서 부르면 뒤 보고가 곧
 *   그 국면의 델타다.  주기 보고와 섞이지 않게 주기는 길게(`JIT_STATS=fam:99999,…`) 준다. */
void jit_stats_phase(void)
{
    BOOLEAN due[JST_N];
    UINT64 now = tsc_to_us(tsc_now());
    for (int i = 0; i < JST_N; i++) {
        due[i] = g_jst[i].on && jst_jit_periodic(i);
        if (due[i]) g_jst[i].next_us = now + g_jst[i].period_us;
    }
    serial_printf("[perf-phase] ---\n");
    jit_stats_emit(due);
    win_report();                                     /* §win0 — 켜졌을 때만 (JIT_STATS 와 무관하게 국면 경계마다) */
}
static void jit_stats_emit(const BOOLEAN *due)
{
    if (due[JST_FAM]) {   /* §fam-count — 창 동안 «실행된» 명령을 (모드 · 족 · 형태) 칸별로, 많은 순 (0 인 칸은 안 찍는다) */
        static const char *const mn[4] = { "real", "v86", "pm16", "pm32" };
        static const char *const fm[JFAM_FORMS] = { "", " m읽기", " m쓰기", " x87m", " mRMW" };
        static UINT64 prev[JFAM_SLOTS], d[JFAM_SLOTS];
        UINT64 tot = 0;
        const UINT64 *cur = jit_fam_counts();
        for (UINT32 i = 0; i < JFAM_SLOTS; i++) { d[i] = cur[i] - prev[i]; prev[i] = cur[i]; tot += d[i]; }
        if (tot) {
            serial_printf("[fam] Δ %lu 명령\n", tot);
            for (;;) {
                UINT32 m = 0;
                for (UINT32 i = 1; i < JFAM_SLOTS; i++) if (d[i] > d[m]) m = i;
                if (!d[m]) break;
                UINT32 cs = m / 4u, fam = cs / JFAM_FORMS;
                UINT64 p10 = d[m] * 1000 / tot;
                char un[32];
                if (cs == JFAM_BLK_CASE) snprintf(un, sizeof un, "(블록 진입)");
                else if (cs >= JFAM_CASES) {             /* §fam-unk — 오피코드 키 */
                    UINT32 key = cs - JFAM_CASES, op = key / 8u;
                    int o = snprintf(un, sizeof un, op >= 256u ? "(미분류) 0F %02X" : "(미분류) %02X", op & 0xFFu);
                    if (fam_unk_is_group(op)) snprintf(un + o, sizeof un - (size_t)o, "/%u", key % 8u);
                }
                serial_printf("[fam] %a %a%a %lu %lu.%lu%%\n", mn[m % 4u],
                              cs >= JFAM_CASES ? un : fam ? g_fam_name[fam] : "(미분류)",
                              cs >= JFAM_CASES ? "" : fm[cs % JFAM_FORMS], d[m], p10 / 10, p10 % 10);
                d[m] = 0;
            }
        }
    }
    if (due[JST_DEV]) { ioport_stat_report(); mmio_stat_report(); }   /* §dev-stat — 포트·MMIO 빈도 */
    if (due[JST_MEM]) mem_stat_report();                 /* §mem-stat — 한 줄 */
    if (due[JST_LINK]) { extern void ptw_stats_delta(void); win_stats_delta(); ptw_stats_delta(); }                /* §win0 · §win-pg — 창 계수 (창 델타 · link: mem 은 재생을 깬다) */
    if (due[JST_MEM]) {   /* §fast — 소프트 TLB 비우기 (창 델타).  «전체» 가 창마다 수천이면 재채움 폭풍이다 (SR JPLOGO 2026-09-18). */
        extern UINT64 g_tlb_flush_n_all, g_tlb_flush_n_gpa, g_tlb_flush_n_range;
        static UINT64 p_fa, p_fg, p_fr;
        serial_printf("[jit] Δ TLB 비우기: 전체 %lu · 프레임 %lu · 범위 %lu\n",
                      g_tlb_flush_n_all - p_fa, g_tlb_flush_n_gpa - p_fg, g_tlb_flush_n_range - p_fr);
        p_fa = g_tlb_flush_n_all; p_fg = g_tlb_flush_n_gpa; p_fr = g_tlb_flush_n_range;
        win_report();                                 /* §win0 (켜졌을 때만 찍는다) */
    }
    if (due[JST_RES]) {
        serial_printf("[jit] §flat-axis: 게이트 생략 %lu (누적, 번역 시간)\n", g_flat_skips);
        serial_printf("[jit] §mem-b: 앞 구멍 B %lu · A %lu (누적, 번역 시간)\n", g_mem_b_front, g_mem_a_front);
        serial_printf("[jit] §res: 놓기 %u (누적)\n", (UINT64)g_jlink_res_placed);
        serial_printf("[jit] §insn-bound 실측 구멍 최대: r0=%u r2=%u r3=%u r4=%u r5=%u r6=%u r7=%u r8=%u r9=%u r10=%u (표: r0=%u r3=%u r4=%u r7=%u r8=%u r9=%u r10=%u)\n",
                      (UINT64)g_hole_max[0], (UINT64)g_hole_max[2], (UINT64)g_hole_max[3], (UINT64)g_hole_max[4],
                      (UINT64)g_hole_max[5], (UINT64)g_hole_max[6], (UINT64)g_hole_max[7], (UINT64)g_hole_max[8], (UINT64)g_hole_max[9], (UINT64)g_hole_max[10],
                      (UINT64)g_insn_bound_hole[0], (UINT64)g_insn_bound_hole[3], (UINT64)g_insn_bound_hole[4], (UINT64)g_insn_bound_hole[7], (UINT64)g_insn_bound_hole[8], (UINT64)g_insn_bound_hole[9], (UINT64)g_insn_bound_hole[10]);
        serial_printf("[jit] §slow-census: 읽기 %u · RMW %u · 쓰기 %u · 잔류읽기 %u · 잔류쓰기 %u (누적, 느린 길 입구)\n",
                      (UINT64)g_slow_mem[0], (UINT64)g_slow_mem[1], (UINT64)g_slow_mem[2],
                      (UINT64)g_slow_mem[3], (UINT64)g_slow_mem[4]);
    }
    if (due[JST_CORE]) win_report();                  /* §win0 — 켜졌을 때만 (core 는 번역 코드를 안 바꾼다) */
    if (due[JST_CORE]) {
        /* ★누적이 뜻이 있는 둘만 «누적» 이라 이름 붙여 남긴다: 아레나 크기(단조 증가량)·최장 블록. */
        static UINT64 p_built, p_run, p_resets, p_reuse, p_grows, p_bytes, p_insn;
        static UINT64 p_cold, p_conflict, p_smc, p_false, p_real, p_untrans;
        UINT64 d_built = g_jit_blocks_built - p_built, d_run   = g_jit_blocks_run - p_run;
        UINT64 d_bytes = g_jit_bytes_emit   - p_bytes;
        UINT64 d_cold  = g_jit_miss_cold - p_cold, d_conf = g_jit_miss_conflict - p_conflict;
        UINT64 d_smcm  = g_jit_miss_smc  - p_smc;
        UINT64 d_false = g_jit_smc_false - p_false, d_real = g_jit_smc_real - p_real;
        UINT64 d_untr  = g_jit_untrans   - p_untrans;
        /* 이 창에 번역이 없었으면 «-» — 0 으로 찍으면 「블록이 0 바이트」로 읽힌다. */
        char bpb[16]; UINT32 bpn = 0;
        if (d_built) { UINT64 v = d_bytes / d_built, div = 1;
                       while (v / div >= 10) div *= 10;
                       for (; div; div /= 10) bpb[bpn++] = (char)('0' + (v / div) % 10);
        } else bpb[bpn++] = '-';
        bpb[bpn] = 0;
        serial_printf("[jit] Δ built=%d C진입=%d resets=%d reuse=%d grows=%d "
                      "| hostB/blk=%s · hostB/insn=%lu.%lu (Δ %lu B / %lu 명령) | 아레나 %d MB | 최장 %d 명령 · >64 블록 %d (누적) | 링 바퀴 %lu · 죽임 %lu (누적)\n",
                      d_built, d_run,
                      g_jit_code_resets - p_resets, g_jit_code_reuse - p_reuse,
                      g_jit_grows - p_grows,
                      bpb,
                      (g_jit_insn_built - p_insn) ? d_bytes / (g_jit_insn_built - p_insn) : 0,
                      (g_jit_insn_built - p_insn) ? (d_bytes * 10 / (g_jit_insn_built - p_insn)) % 10 : 0,
                      d_bytes, g_jit_insn_built - p_insn,
                      (UINT64)(g_jit_total_bytes >> 20),
                      (UINT64)g_jit_ninsn_max, (UINT64)g_jit_blocks_over64, g_jit_ring_laps, g_jit_ring_kills);
        p_built = g_jit_blocks_built; p_run = g_jit_blocks_run;
        p_resets = g_jit_code_resets; p_reuse = g_jit_code_reuse; p_grows = g_jit_grows;
        p_bytes = g_jit_bytes_emit; p_insn = g_jit_insn_built;
        p_cold = g_jit_miss_cold; p_conflict = g_jit_miss_conflict; p_smc = g_jit_miss_smc;
        p_false = g_jit_smc_false; p_real = g_jit_smc_real; p_untrans = g_jit_untrans;
        if (d_conf) {   /* §conflict-census — 점유율 + 상위 충돌 쌍 */
            UINT32 live = 0;
            for (UINT32 i = 0; i < g_jit_cache_n; i++)
                if (g_jit_cache[i].valid && g_jit_cache[i].gen == g_dc_gen) live++;
            UINT64 occ10 = (UINT64)live * 1000 / g_jit_cache_n;
            serial_printf("[jit] Δ 충돌 %lu 건 · 캐시 점유 %lu/%lu = %lu.%lu%%%s\n",
                          d_conf, (UINT64)live, (UINT64)g_jit_cache_n,
                          occ10 / 10, occ10 % 10,
                          g_conf_drop ? "  ★표 넘침" : "");
            for (UINT32 r = 0; r < 4u; r++) {   /* 상위 4 쌍 */
                UINT32 best = CONF_N; UINT64 bv = 0;
                for (UINT32 i = 0; i < g_conf_used; i++)
                    if (g_conf[i].n > bv) { bv = g_conf[i].n; best = i; }
                if (best == CONF_N) break;
                serial_printf("[jit]   슬롯 %05x: %08x <-> %08x  (%lu 회, 태그차 %08x)\n",
                              (UINT64)g_conf[best].slot, (UINT64)g_conf[best].a,
                              (UINT64)g_conf[best].b, g_conf[best].n,
                              (UINT64)(g_conf[best].b - g_conf[best].a));
                g_conf[best].n = 0;
            }
            g_conf_used = 0; g_conf_drop = 0;
        }
        UINT64 miss = d_cold + d_conf + d_smcm;
        UINT64 smc  = d_false + d_real;
        /* Two ORTHOGONAL rates:  cache miss = built/run · coverage = untrans/lookup.
         * lookups = hits + miss = (run - built) + miss. */
        UINT64 lookups = (d_run - d_built) + miss;
        UINT64 cmr10   = d_run ? (d_built * 1000) / d_run : 0;
        UINT64 cov10   = lookups ? (d_untr * 1000) / lookups : 0;
        serial_printf("[jit] Δ cache miss=%d.%d%% (built/run) | coverage gap: untrans=%d (%d.%d%% of lookups)\n",
                      cmr10 / 10, cmr10 % 10, d_untr, cov10 / 10, cov10 % 10);
        /* 표본이 0 인 비율은 «--» — 0.0% 로 찍으면 「false 가 없었다」와 「SMC 미스가 아예 없었다」가 같아진다. */
        char fpb[12]; UINT32 fpn = 0;
        if (smc) { UINT64 f10 = (d_false * 1000) / smc;
                   UINT64 w = f10 / 10, f = f10 % 10;
                   if (w >= 100) fpb[fpn++] = (char)('0' + w / 100);
                   if (w >= 10)  fpb[fpn++] = (char)('0' + (w / 10) % 10);
                   fpb[fpn++] = (char)('0' + w % 10);
                   fpb[fpn++] = '.'; fpb[fpn++] = (char)('0' + f); fpb[fpn++] = '%';
        } else { fpb[fpn++] = '-'; fpb[fpn++] = '-'; }
        fpb[fpn] = 0;
        serial_printf("[jit] Δ miss=%d cold=%d conflict=%d smc=%d | smc false=%d real=%d (false=%s)"
                      " | 누적 false=%d real=%d\n",
                      miss, d_cold, d_conf, d_smcm, d_false, d_real, fpb,
                      g_jit_smc_false, g_jit_smc_real);
    }
    if (due[JST_LINK]) {   /* ★§link — 드라이버 진입(C 홉) 수 */
        static UINT64 p_dent;
        UINT64 de = g_jit_drv_entries - p_dent;
        p_dent = g_jit_drv_entries;
        if (!g_jit_link_on)
            serial_printf("[jit] Δ §link: 드라이버 OFF — C 진입 %lu\n", (unsigned long)de);
        else {
            static UINT64 p_out[8], p_out2[3]; UINT64 dout[8]; unsigned q_;
            for (q_ = 0; q_ < 8u; q_++) { dout[q_] = g_jit_drv_out[q_] - p_out[q_]; p_out[q_] = g_jit_drv_out[q_]; }
            { static UINT64 p_tf, p_cs, p_fh, p_dx; serial_printf("[jit] Δ §link: C 진입 %lu · 드라이버 TLB 채우기 %lu · 드라이버 번역 %lu · 체인 안 살림 %lu · 폴트 홉 %lu · 게이트 캐시 %lu/%lu\n", (unsigned long)de, (unsigned long)(g_jit_drv_tlb_fills - p_tf), (unsigned long)(g_jit_drv_xlates - p_dx), (unsigned long)(g_jit_chain_saved - p_cs), (unsigned long)(g_jit_drv_fault_hops - p_fh), (unsigned long)g_gc_hit, (unsigned long)(g_gc_hit + g_gc_miss)); p_tf = g_jit_drv_tlb_fills; p_cs = g_jit_chain_saved; p_fh = g_jit_drv_fault_hops; p_dx = g_jit_drv_xlates; }
            serial_printf("[jit] Δ §link OUT 사유: bail/side %lu · 엣지요청 %lu · no_chain %lu · 종류기타 %lu · 그림자 %lu · TF %lu · 초인종 %lu · 조회 %lu (C 판정: 미스 %lu · 스탬프살림 %lu · ★깨끗한히트 %lu)\n",
                  (unsigned long)dout[0], (unsigned long)dout[1], (unsigned long)dout[2], (unsigned long)dout[3],
                  (unsigned long)dout[4], (unsigned long)dout[5], (unsigned long)dout[6], (unsigned long)dout[7],
                  (unsigned long)(g_jit_drv_out2[0] - p_out2[0]), (unsigned long)(g_jit_drv_out2[1] - p_out2[1]), (unsigned long)(g_jit_drv_out2[2] - p_out2[2]));
            for (q_ = 0; q_ < 3u; q_++) p_out2[q_] = g_jit_drv_out2[q_];
            {   static UINT64 p_why[JIT_DRV_WHY_N]; char wb_[512]; int wn_ = 0;
                for (q_ = 0; q_ < JIT_DRV_WHY_N; q_++) {
                    UINT64 d_ = g_jit_drv_why_n[q_] - p_why[q_]; p_why[q_] = g_jit_drv_why_n[q_];
                    if (d_ && wn_ < (int)sizeof wb_ - 48)
                        wn_ += snprintf(wb_ + wn_, sizeof wb_ - (size_t)wn_, " %s %lu", g_jit_drv_why_name[q_], (unsigned long)d_);
                }
                wb_[wn_] = 0;
                serial_printf("[jit] Δ §link 깨끗한히트의 드라이버 조건:%s\n", wn_ ? wb_ : " (없음)");
            }
            {   static UINT64 p_site[64]; char sb_[512]; int sn_ = 0;
                for (q_ = 0; q_ < 64u; q_++) {
                    UINT64 d_ = g_jit_drv_site_n[q_] - p_site[q_]; p_site[q_] = g_jit_drv_site_n[q_];
                    if (d_ && sn_ < (int)sizeof sb_ - 32)
                        sn_ += snprintf(sb_ + sn_, sizeof sb_ - (size_t)sn_, " #%u:%lu", q_, (unsigned long)d_);
                }
                sb_[sn_] = 0;
                serial_printf("[jit] Δ §link 깨끗한히트의 OUT 자리:%s\n", sn_ ? sb_ : " (없음)");
            }
            { static UINT64 p_eb, p_el, p_eu, p_es;
              static UINT64 p_lq;
              serial_printf("[jit] Δ §edge: 엣지 낸 블록 %lu · 링크 %lu · 되돌림 %lu · STALE %lu · 목표불일치 %lu (누적 링크 %lu) · 드라이버 즉시 링크 %lu\n",
                    (unsigned long)(g_jit_edge_blocks - p_eb), (unsigned long)(g_jit_edge_links - p_el),
                    (unsigned long)(g_jit_edge_unlinks - p_eu), (unsigned long)(g_jit_edge_stale - p_es),
                    (unsigned long)g_jit_edge_nolink, (unsigned long)g_jit_edge_links, (unsigned long)(g_jit_lq_recs - p_lq));
              p_eb = g_jit_edge_blocks; p_el = g_jit_edge_links; p_eu = g_jit_edge_unlinks; p_es = g_jit_edge_stale; p_lq = g_jit_lq_recs; }
            { static UINT64 p_gs, p_gf;
              serial_printf("[jit] Δ §gl: 칸 출구 낸 것 %lu · 드라이버가 채운 칸 %lu (누적 %lu · %lu)\n",
                    (unsigned long)(g_gl_sites - p_gs), (unsigned long)(g_gl_fills - p_gf),
                    (unsigned long)g_gl_sites, (unsigned long)g_gl_fills);
              p_gs = g_gl_sites; p_gf = g_gl_fills; }
            serial_printf("[jit] Δ §smc-slowpg: 느린 모양(상한·창 금지) 페이지 목록 %u · 식어서 블록을 버린 페이지 (누적) %lu\n",
                          (unsigned)g_sg_cutn, (unsigned long)g_sg_decay_pages);
            serial_printf("[jit] §wsite-decay: 되돌린 자리 (누적) %lu · 표 %u/%u · 표가 차서 못 단 자리 %lu\n",
                          (unsigned long)g_wsd_undone, (unsigned)(g_wsd_hi - g_wsd_nfree), (unsigned)WSD_N, (unsigned long)g_wsd_full);
            { static UINT64 p_ib[2];
              serial_printf("[jit] Δ §inblock: 블록 안 뒤로 점프 낸 것 %lu · 초인종 이탈 %lu (누적 %lu · %lu)\n",
                    (unsigned long)(g_jit_inblock_emit - p_ib[0]), (unsigned long)(g_jit_inblock_bell - p_ib[1]),
                    (unsigned long)g_jit_inblock_emit, (unsigned long)g_jit_inblock_bell);
              p_ib[0] = g_jit_inblock_emit; p_ib[1] = g_jit_inblock_bell; }
        }
    }
    if (due[JST_INVAL]) {
        {   static UINT64 p_is;
            serial_printf("[jit] Δ §imm-patch 즉치살림=%lu\n", g_imp_saved - p_is); p_is = g_imp_saved; }
        {   /* §xlate-time — 미스 종류별 재번역 시간 (창 델타) */
            static UINT64 p_xc[3], p_xn[3], p_tsc;
            UINT64 now_tsc = tsc_rdtsc();
            /* 첫 창은 기준점이 없다 — 「창의 %」를 생략한다(0 으로 찍으면 «공짜» 로 읽힌다). */
            UINT64 d_tsc = p_tsc ? now_tsc - p_tsc : 0;
            p_tsc = now_tsc;
            UINT64 dxc[3], dxn[3], xtot = 0, xn = 0;
            for (UINT32 i = 0; i < 3; i++) {
                dxc[i] = g_xlt_cyc[i] - p_xc[i]; p_xc[i] = g_xlt_cyc[i];
                dxn[i] = g_xlt_n[i]   - p_xn[i]; p_xn[i] = g_xlt_n[i];
                xtot += dxc[i]; xn += dxn[i];
            }
            if (xn) {
                static const char *XN[3] = { "cold", "conflict", "smc" };
                serial_printf("[jit] Δ 재번역 %lu us (%lu 건)", tsc_per_us ? xtot / tsc_per_us : 0, xn);
                if (d_tsc) {
                    UINT64 p10 = xtot * 1000 / d_tsc;
                    serial_printf(" = 창의 %lu.%lu%%", p10 / 10, p10 % 10);
                }
                serial_printf(":");
                BOOLEAN xfirst = TRUE;   /* 구분자는 «다음» 항목 앞에 — 0 건인 종류는 건너뛴다 */
                for (UINT32 i = 0; i < 3; i++) {
                    if (!dxn[i]) continue;
                    UINT64 p10 = xtot ? dxc[i] * 1000 / xtot : 0;
                    UINT64 us  = tsc_per_us ? dxc[i] / tsc_per_us : 0;
                    serial_printf("%s %s %lu건/%lu us/%lu.%lu%%", xfirst ? "" : " ·",
                                  XN[i], dxn[i], us, p10 / 10, p10 % 10);
                    xfirst = FALSE;
                }
                serial_printf("\n");
            }
        }
    }
    if (due[JST_XLT]) {   /* §xlt-only — 성공한 번역만 센다 (실패 판은 fn 이 없어 위에서 나간다) */
        static UINT64 p_tr, p_pre, p_miss, p_n;
        UINT64 dn = g_xo_n - p_n, dtr = g_xo_tr - p_tr, dpr = g_xo_pre - p_pre, dmi = g_xo_miss - p_miss;
        p_n = g_xo_n; p_tr = g_xo_tr; p_pre = g_xo_pre; p_miss = g_xo_miss;
        if (dn && tsc_per_us)
            serial_printf("[jit] Δ xlt %lu 건 · 번역 %lu us (%lu ns/블록) · 미스 전체 %lu us (%lu ns/블록) · 앞 %lu ns/블록 · 뒤 %lu ns/블록\n",
                          (unsigned long)dn, (unsigned long)(dtr / tsc_per_us), (unsigned long)(dtr * 1000 / tsc_per_us / dn),
                          (unsigned long)(dmi / tsc_per_us), (unsigned long)(dmi * 1000 / tsc_per_us / dn),
                          (unsigned long)(dpr * 1000 / tsc_per_us / dn), (unsigned long)((dmi - dtr - dpr) * 1000 / tsc_per_us / dn));
    }
    if (due[JST_TERM]) {
        /* §block-end — 「블록이 왜 끝났나」를 창 델타로.  브레이커 히스토그램의 1위를 «지은 블록» 분모에 대고 읽는다. */
        {
            static UINT64 p_end[JEND_N], p_none;
            UINT64 de[JEND_N], tot = 0, dnone = g_jit_end_none - p_none;
            p_none = g_jit_end_none;
            for (UINT32 r = 0; r < JEND_N; r++) {
                de[r] = g_jit_end[r] - p_end[r]; p_end[r] = g_jit_end[r]; tot += de[r];
            }
            if (tot) {
                serial_printf("[jit] Δ 블록 종결 %lu 건:", tot);
                for (UINT32 r = 0; r < JEND_N; r++) {
                    if (!de[r]) continue;
                    UINT64 p10 = de[r] * 1000 / tot;
                    serial_printf(" %s %lu.%lu%%", JEND_NAME[r], p10 / 10, p10 % 10);
                }
                if (dnone) serial_printf(" | 0명령 %lu", dnone);
                if (g_jit_line_clamp)
                    serial_printf("  ★라인클램프 %lu (SMC 커버 잘림)", g_jit_line_clamp);
                if (g_jit_win_jrcxz)
                    serial_printf("  창(jrcxz 판) %lu", g_jit_win_jrcxz);
                serial_printf("\n");
            }
        }
        {   /* block-breakers — 누적·느림 (이 표만 창 델타가 아니다) */
            UINT32 top[8] = {0}, topc[8] = {0};
            for (UINT32 i = 0; i < 512; i++) {
                UINT32 cnt = g_jit_break_op[i];
                if (!cnt) continue;
                for (int t = 0; t < 8; t++)
                    if (cnt > topc[t]) {
                        for (int u = 7; u > t; u--) { topc[u] = topc[u-1]; top[u] = top[u-1]; }
                        topc[t] = cnt; top[t] = i; break;
                    }
            }
            serial_printf("[jit] block-breakers (★누적 — 이 표만 창 델타가 아니다, rep-prefixed=%d):\n", g_jit_break_rep);
            for (int t = 0; t < 8 && topc[t]; t++) {
                const char *nm = jit_break_name(top[t]);
                if (nm)               serial_printf("[jit]   %s = %d\n", nm, (UINT64)topc[t]);
                else if (top[t] >= 256) serial_printf("[jit]   0F%02x = %d\n", (UINT64)(top[t]-256), (UINT64)topc[t]);
                else                  serial_printf("[jit]   op %02x = %d\n", (UINT64)top[t], (UINT64)topc[t]);
            }
        }
    }
}

/* Resolve (translating + caching on miss) and run ONE native block at the
 * current RIP.  Returns the guest instructions executed (0 = nothing here is
 * translatable → caller interprets one instruction).  *chainable is set TRUE iff
 * the block fully committed THROUGH a branch terminator — c->rip then holds the
 * successor RIP and the chain driver may continue without the jit boundary. */
/* Deliver a JIT-raised synchronous fault (g_jit_fault) the way the JIT
 * would: real-mode IVT push, or the PM/V86 IDT gate.  c->rip is the faulting
 * instruction (the executor advanced it there), i.e. the fault-return address.
 * Returns TRUE if delivered (c->rip now = handler entry, resume there); FALSE if
 * the current mode's delivery isn't modelled — the caller then drops to the VM,
 * mirroring the JIT's own PM/V86 #DE fallback.  Clears g_jit_fault. */
static BOOLEAN jit_deliver_fault(vcpu_t *v, jit_cpu_t *c)
{
    UINT8 vec = g_jit_fault.vec; INT32 err = g_jit_fault.err;
    g_jit_fault.active = 0;
    if (!(c->cr0 & 1u)) { jit_deliver_irq(c, vec); return TRUE; }   /* real mode IVT */
    /* ★PM/V86 은 `pm_deliver_fault` 와 **같은 겹**이다 — RF 규칙이 거기 한 벌이다
     * (2026-09-11: 여기서 벡터링을 직접 불러 RF 없는 이미지를 밀고 있었다.  mmu.c). */
    return fault_deliver_rf(v, c, vec, err);
}

/* Unified post-bail fault delivery for the JIT executor.  A mem/stack helper that
 * faulted left the JIT's pending-walk fault set (g_pgflt #PF / g_pmflt
 * #GP/#SS — the JIT mem slow path CALLs the same lmem_get/put/stack choke points);
 * a divide raised g_jit_fault (#DE).  c->rip is the faulting instruction.  Deliver
 * whichever is pending, reusing the jit's own vectoring.  TRUE ⇒ delivered
 * (resume at the handler, no VM redo); FALSE ⇒ none pending or mode unmodeled. */
static BOOLEAN jit_deliver_pending(vcpu_t *v, jit_cpu_t *c)
{
    if (g_pgflt_set && pg_deliver_fault(v, c) == STEP_OK) return TRUE;
    if (g_pmflt_set && pm_deliver_fault(v, c) == STEP_OK) return TRUE;
    if (g_jit_fault.active) return jit_deliver_fault(v, c);
    return FALSE;
}

/* Classify a native block run by its committed-instruction count — the step_res_t
 * the run loop consumes (the vocabulary jit_run_one / jit_step_one return).  A short
 * commit is a mem bail / coverage gap on that instruction ⇒ STEP_FALLBACK (the VM
 * redoes it, delivering any fault natively).  Full commit ⇒ STEP_OK.  Shared by
 * jit_run_one and jit_step_one.  (★HLT 는 더는 특별하지 않다 — ③: 겹이 기다리고 rip 을
 * 값으로 내니 보통의 종결자다; 옛 STEP_HALT 는 사라졌다.) */
/* (§x87-deferred-flush · `jit_fpu_settle` — C 로 돌아올 때마다 내리던 자리 — 는 §x87-always 로 없어졌다: 창 안에서 x87 은
 *  늘 얹혀 있고, 이미지가 필요한 자리 (창 끝 · 스냅샷 · 이미지 겹) 가 내보낸다.) */

/* ══ ★★§x87-silicon-trap — SIGFPE 핸들러 = «VM exit + #MF 주입» (2026-09-12) ═══════
 *
 * 네이티브 FP 블록은 게스트 CW 그대로 돈다 (`fpu.c` §x87-silicon-trap).  게스트가
 * 언마스크한 예외가 서면 실리콘이 정의된 자리 — 그 뒤의 **다음 waiting op** — 에서
 * #MF 를 내고, 리눅스가 그것을 SIGFPE 로 준다.  트랩한 명령은 **안 돌았고** rip 이
 * 그것을 가리키며, 프레임의 fpstate 는 예외를 올린 op 뒤의 게스트 상태(ES 선 채,
 * 결과는 실리콘이 안 썼다)다 — 2026-09-12 실측 (`scratchpad/fpe/probe.c`).
 *
 * 핸들러가 하는 일은 KVM 이 VM exit 에서 하는 것과 같다:
 *   ① 자리 찾기 — `jit_cur_block()` 의 fp-site 표에서 rip 을 `k` 로 (표에 없으면 진짜
 *      결함이라 **크래시 핸들러로 넘긴다** — 조용히 넘기지 않는다).
 *   ② PM(배달 가능) — `k` 로 «바일» 시킨다: RAX = k · RSP 되감기 · RIP = 블록 꼬리의
 *      `pop rbx; ret`.  잔류 플래그가 살아 있는 자리면 프레임의 EFLAGS 를 `c->rflags`
 *      에 앉힌다 (블록 끝 flush 와 같은 마스크).  #MF 를 **예약**하고(`jit_raise_fault`)
 *      배달은 디스패처가 한다 — 거기서만 rip 이 폴트한 명령이다.  FP 상태는 sigreturn
 *      이 프레임의 것(= 게스트 상태)을 호스트 FPU 에 되돌리므로 게스트 x87 이 얹힌
 *      채로 나간다 (§x87-always) — 손댈 것이 없다.
 *   ③ 리얼/V86(배달 불가 — IVT 16 은 INT 10h) — 소프트웨어 경로의 정책 그대로
 *      「ES 는 남기고 명령은 돈다」: 프레임 FSW 의 ES|B 를 지우고 **같은 rip 으로
 *      돌아간다** (op 이 돈다).  ES 는 브래킷 leave 가 플래그·마스크에서 다시 세운다
 *      (`sw & ~cw & 0x3F → ES|B`, 소프트웨어 경로의 `x87_host_mask_leave` 와 같은 식).
 * ★비용은 트랩할 때만 — 마스크된 게스트는 이 핸들러가 한 번도 안 불린다. */
static volatile UINT64 g_fpe_pm, g_fpe_rm;
/* 처리기 핵심 — 밖(SIGFPE · ucontext)과 VM 안(#MF·#XM · r0 프레임 + XSAVE 영역)이 같이 쓴다.
 *   rip/rsi/efl = 프레임의 칸 · home[8] = 집 여덟(RAX RCX RDX RBX R12 R13 R14 R15)의 칸 · cwd/swd = FXSAVE 배치의 FCW/FSW.
 *   0 = 처리했다 (프레임을 고쳤다) · −1 = 우리 자리가 아니다 (호출자가 치명으로). */
static int jit_fpe_core(UINT64 *rip_p, UINT64 *rsi_p, UINT64 efl, UINT64 *home[8], jit_cpu_t *c, UINT16 *cwd, UINT16 *swd)
{
    const UINT64 rip = *rip_p;
    const jit_block_t *b = jit_cur_block();
    const jit_fpsite_t *fs; unsigned i;
    if (!b || rip < (UINT64)(UINTN)b->fn || rip >= (UINT64)(UINTN)b->fn + b->code_len) return -1;
    fs = jit_block_fps(b);
    for (i = 0; i < b->nfps; i++)
        if ((UINT64)(UINTN)b->fn + fs[i].off == rip) break;
    if (i == b->nfps) return -1;
    if (!((c->cr0 & 1u) && !(c->rflags & RFLAGS_VM))) {
        /* ③ 리얼/V86 — 그 op 을 «마스크 강제로» 돌린다.  ★ES|B 만 지워서는 안 된다:
         *   XRSTOR 는 ES 를 「플래그 & ~마스크」로 **다시 유도**하므로(실측 2026-09-12,
         *   probe2: 지워도 같은 rip 에서 6 번 재트랩) 보류 중인 종류를 CW 에서 마스크해야
         *   복원이 ES 를 안 세운다.  원래 CW 는 브래킷 leave 가 이미지에 되돌리고 ES|B 를
         *   플래그·원래 마스크에서 다시 세운다 — 위임 엔진 `x87_exec` 의 «마스크 강제 →
         *   write-back → ES 재유도» 와 같은 동작이다. */
        if (!g_x87_cw_patched) { g_x87_cw_patch = *cwd; g_x87_cw_patched = 1; }
        g_jit_exit = 1;                            /* ★§x87-chain — 강제 마스크를 체인 끝까지만: 다음 홉에서 C 가 내리며 CW 를 되돌린다 */
        *cwd |= (UINT16)(*swd & 0x3Fu);
        *swd &= (UINT16)~0x8080u;
        g_fpe_rm++;
        {   UINT64 n = g_fpe_rm, p10 = 1;
            while (p10 < n) p10 *= 10;
            if (p10 == n) engine_log("[x87] §silicon-trap 리얼/V86 마스크 강제 %lu (PM #MF %lu)\n",
                                        (unsigned long)n, (unsigned long)g_fpe_pm); }
        return 0;
    }
    /* ② PM — 이 op «전» 까지 커밋하고 #MF 예약 */
    {   /* ★(DESIGN-RESIDENCY §12) 꼬리(`ret`)로 나가면 호출자가 레지스터의 집 여덟을 flush-8 한다.  트랩 자리에서
         *   집이 살아 있으면(`homes`) 그 값이 정본이라 그대로 두고(파일에도 적어 둔다 — 뒤의 폴트 전달이
         *   파일을 본다), 죽어 있으면(wrap 몸) 레지스터가 쓰레기라 **파일 → 프레임** 으로 되올려 호출자의
         *   flush 가 같은 값을 되쓰게 한다. */
        unsigned q_;
        if (fs[i].homes) for (q_ = 0; q_ < 8u; q_++) c->gpr[q_] = *home[q_];
        else             for (q_ = 0; q_ < 8u; q_++) *home[q_] = c->gpr[q_];
    }
    if (fs[i].live)
        c->rflags = (c->rflags & ~(UINT64)JIT_FLAGS_ARITH) | (efl & JIT_FLAGS_ARITH);
    c->rflags |= (1ull << 16);                     /* fault-class RF (pm_deliver_fault 와 같은 계약) */
    jit_raise_fault(16, -1);                       /* #MF — 오류코드 없음.  디스패처가 배달한다 */
    {   const UINT16 *cy_ = jit_block_cyc(b);      /* 이탈값 = ESI (블록 ABI, DESIGN-CHAIN §6) — §pacer 사이클 칸은 출구 표에서 (드라이버가 청구한다) */
        *rsi_p = (UINT64)fs[i].k | (cy_ ? (UINT64)cy_[fs[i].k] << JIT_RET_CYC_SHIFT : 0u); }
    *rip_p = (UINT64)(UINTN)b->fn + b->code_len - JE_EXIT_TAIL_LEN;   /* 블록 끝의 `je_exit_to_c` 꼬리 */
    g_fpe_pm++;
    {   UINT64 n = g_fpe_pm, p10 = 1;
        while (p10 < n) p10 *= 10;
        if (p10 == n) engine_log("[x87] §silicon-trap PM #MF %lu (리얼/V86 마스크 강제 %lu)\n",
                                    (unsigned long)n, (unsigned long)g_fpe_rm); }
    return 0;
}
/* 치명 경로 — VMM 의 크래시 처리기 (vmm_main.c: 로그 링 비우기 · 레지스터 · 백트레이스) 로.  그것이 없는 바이너리에선 기본 동작. */
extern void vmm_crash_handler(int sig, siginfo_t *si, void *uc) __attribute__((weak));
static void jit_fatal_signal(int sig, siginfo_t *si, void *ucv)
{
    if (vmm_crash_handler) vmm_crash_handler(sig, si, ucv);
    signal(sig, SIG_DFL);
    raise(sig);
}
static void jit_fpe_handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    greg_t *g = uc->uc_mcontext.gregs;
    struct _libc_fpstate *fx = uc->uc_mcontext.fpregs;
    UINT64 *home[8] = { (UINT64 *)&g[REG_RAX], (UINT64 *)&g[REG_RCX], (UINT64 *)&g[REG_RDX], (UINT64 *)&g[REG_RBX],
                        (UINT64 *)&g[REG_R12], (UINT64 *)&g[REG_R13], (UINT64 *)&g[REG_R14], (UINT64 *)&g[REG_R15] };
    if (fx && jit_fpe_core((UINT64 *)&g[REG_RIP], (UINT64 *)&g[REG_RSI], (UINT64)g[REG_EFL], home,
                           (jit_cpu_t *)(UINTN)g[REG_RBP], &fx->cwd, &fx->swd) == 0)
        return;
    /* JIT 블록 밖(또는 표에 없는 자리)의 SIGFPE — 우리 결함이다.  크래시 핸들러로 */
    serial_printf("[x87] SIGFPE outside a JIT fp-site: rip=%p block=%p — fatal\n",
                  (void *)(UINTN)g[REG_RIP], (void *)jit_cur_block());
    jit_fatal_signal(sig, si, ucv);
}
/* §ring0 — VM 안 #MF·#XM (ring0.c `r0_mf_entry` → `r0_fpe_c` → 여기).  프레임 = r0_frame_t · fx = XSAVE 영역 (앞은 FXSAVE 배치). */
typedef struct { UINT64 r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rdi, rsi, rdx, rcx, rax, err, rip, cs, rflags, rsp, ss; } jit_r0_frame_t;
static int jit_fpe_vm(void *fv, void *fxv)
{
    jit_r0_frame_t *f = (jit_r0_frame_t *)fv;
    UINT16 *fx = (UINT16 *)fxv;                    /* [0] = FCW · [1] = FSW */
    UINT64 *home[8] = { &f->rax, &f->rcx, &f->rdx, &f->rbx, &f->r12, &f->r13, &f->r14, &f->r15 };
    if (jit_fpe_core(&f->rip, &f->rsi, f->rflags, home, (jit_cpu_t *)(UINTN)f->rbp, &fx[0], &fx[1]) == 0) return 0;
    serial_printf("[x87] VM 안 #MF/#XM — JIT fp-site 밖: rip=%p block=%p — fatal\n", (void *)(UINTN)f->rip, (void *)jit_cur_block());
    return -1;
}
/* ★§x87-reg-ud 안전망 — SIGILL 은 폴백이 아니라 «이름 붙여 죽는» 자리다.  JIT 블록 안이면 그 블록의 게스트
 *   CS:IP·가장 가까운 fp-site 를 찍는다: 「표(`g_x87_reg_ud`)에 구멍이 있다」는 뜻이지 게스트 #UD 로 바꿔 줄
 *   일이 아니다 (호스트와 게스트 모델이 다르다).  블록 밖이면 우리 인코더/코드의 결함.  둘 다 SIG_DFL 로 넘긴다. */
static void jit_ill_handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    UINT64 rip = (UINT64)uc->uc_mcontext.gregs[REG_RIP];
    const jit_block_t *b = jit_cur_block();
    const UINT8 *ip = (const UINT8 *)(UINTN)rip;
    if (b && rip >= (UINT64)(UINTN)b->fn && rip < (UINT64)(UINTN)b->fn + b->code_len) {
        jit_cpu_t *c = (jit_cpu_t *)(UINTN)uc->uc_mcontext.gregs[REG_RBP];
        serial_printf("[jit] ★★SIGILL «안» — 블록 %p+%u (게스트 %x:%x 블록 머리) 호스트 바이트 %02x %02x %02x: "
                      "게스트 바이트를 그대로 태운 자리 — §x87-reg-ud 표에 구멍이 있다 (예약 인코딩이 PLAIN 으로 갔다).  fatal\n",
                      (void *)b->fn, (UINT64)(rip - (UINT64)(UINTN)b->fn),
                      (UINT64)c->seg[VM_SEG_CS].selector, (UINT64)c->rip,
                      (UINT64)ip[0], (UINT64)ip[1], (UINT64)ip[2]);
    } else {
        serial_printf("[jit] ★★SIGILL 블록 밖: rip=%p 바이트 %02x %02x %02x — 우리 코드/인코더 결함.  fatal\n",
                      (void *)(UINTN)rip, (UINT64)ip[0], (UINT64)ip[1], (UINT64)ip[2]);
    }
    jit_fatal_signal(sig, si, ucv);
}
static void jit_fpe_install(void)
{
    struct sigaction sa; __builtin_memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = jit_fpe_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGFPE, &sa, (struct sigaction *)0);
    sa.sa_sigaction = jit_ill_handler;                 /* §x87-reg-ud 안전망 */
    sigaction(SIGILL, &sa, (struct sigaction *)0);
    {   extern int (*g_r0_fpe_hook)(void *f, void *fx); g_r0_fpe_hook = jit_fpe_vm; }   /* §ring0 — VM 안에서도 같은 처리 */
}

static step_res_t jit_classify(const jit_block_t *b, UINT32 done)
{
    if (done < b->ninsn) return STEP_FALLBACK;
    return STEP_OK;
}

/* Runs ONE block at the current RIP.  Returns the step_res_t for the block's last
 * instruction (STEP_OK = fully committed / chainable — HLT 도 이제 여기다 (③);
 * STEP_FALLBACK = mem bail or coverage gap → VM); the committed-instruction count
 * is written to *done_out, and *chainable says whether the chain driver may
 * continue (branch terminator, not no_chain). */
/* ══ ★직접 엣지 — 링크·되돌리기 (DESIGN-CHAIN §5-b·§6 — 자검 판) ═══════════════════════════════
 * 링크 = A 의 엣지 i 의 `jmp rel32` 를 B.fn 으로 패치 + B 의 in 사슬에 (A,i).  되돌리기 = 블록이 죽을 때(퇴거·재번역) 들어오는
 * 엣지를 전부 자기 스텁으로 되돌리고, 나가는 엣지를 목표들의 in 사슬에서 뺀다 — 안 빼면 목표가 죽을 때 «남의 영역» 을 패치한다.
 * 전부 C 에서만 (단일 스레드).  노드 인코딩 = (블록 번호+1)<<1 | 엣지, 0 = 없음. */
#define JL_NODE(idx, e)   ((((UINT32)(idx) + 1u) << 1) | (UINT32)(e))
#define JL_IDX(node)      (((node) >> 1) - 1u)
static void jit_edge_patch(jit_block_t *a, unsigned i, const UINT8 *target)
{
    jit_link_t *l = jit_block_link(a);
    UINT8 *site = (UINT8 *)(void *)a->fn + l->edge_off[i];
    INT64 rel = (INT64)(UINTN)target - (INT64)(UINTN)(site + 4);
    site[0] = (UINT8)rel; site[1] = (UINT8)(rel >> 8); site[2] = (UINT8)(rel >> 16); site[3] = (UINT8)(rel >> 24);
}
static void jit_block_unlink(jit_block_t *b)
{
    if (!b->code_len || b < g_jit_cache || b >= g_jit_cache + g_jit_cache_n) return;   /* 스텝 캐시 블록은 링크가 없다 */
    jit_link_t *l = jit_block_link(b);
    UINT32 node = l->in_head, me = (UINT32)(b - g_jit_cache);
    while (node) {                                             /* 들어오는 엣지 → 스텁으로 되돌린다 */
        jit_block_t *a = &g_jit_cache[JL_IDX(node)]; unsigned i = node & 1u;
        jit_link_t *la = jit_block_link(a);
        UINT32 next = la->edge_next[i];
        jit_edge_patch(a, i, (const UINT8 *)(const void *)a->fn + la->edge_stub[i]);
        la->edge_target[i] = 0; la->edge_next[i] = 0;
        g_jit_edge_unlinks++;
        node = next;
    }
    l->in_head = 0;
    for (unsigned i = 0; i < l->nedge; i++) {                  /* 나가는 엣지 → 목표의 in 사슬에서 뺀다 */
        if (!l->edge_target[i]) continue;
        jit_block_t *t = &g_jit_cache[JL_IDX(l->edge_target[i])];
        jit_link_t *lt = jit_block_link(t);
        UINT32 want = JL_NODE(me, i), *pp = &lt->in_head;
        while (*pp && *pp != want) { jit_block_t *x = &g_jit_cache[JL_IDX(*pp)]; pp = &jit_block_link(x)->edge_next[*pp & 1u]; }
        if (*pp == want) *pp = l->edge_next[i];
        l->edge_target[i] = 0; l->edge_next[i] = 0;
    }
}
/* ★JIT_LINK_AUDIT=1 — «나온 블록» 의 나가는 엣지가 링크돼 있으면 목표가 살아 있고·rip 이 맞고·jmp 가 실제로 그 목표를
 *   가리키고·목표의 in 사슬에 자기가 있는지, 들어오는 사슬의 각 A 가 살아 있고 그 엣지가 나를 가리키는지 걷는다 (§5-d). */
static void jit_link_audit(jit_block_t *b)
{
    jit_link_t *l = jit_block_link(b);
    for (unsigned i = 0; i < l->nedge; i++) {
        if (!l->edge_target[i]) continue;
        jit_block_t *t = &g_jit_cache[JL_IDX(l->edge_target[i])];
        UINT8 *site = (UINT8 *)(void *)b->fn + l->edge_off[i];
        INT32 rel = (INT32)((UINT32)site[0] | ((UINT32)site[1] << 8) | ((UINT32)site[2] << 16) | ((UINT32)site[3] << 24));
        const UINT8 *dst = site + 4 + rel;
        UINT32 want = JL_NODE(b - g_jit_cache, i), n = jit_block_link(t)->in_head; BOOLEAN inlist = FALSE;
        while (n) { if (n == want) { inlist = TRUE; break; } jit_block_t *x = &g_jit_cache[JL_IDX(n)]; n = jit_block_link(x)->edge_next[n & 1u]; }
        if (!t->valid || t->rip != l->edge_rip[i] || dst != (const UINT8 *)(const void *)t->fn || !inlist)
            jit_strict_die("§link-audit", !t->valid ? "목표가 죽었다" : t->rip != l->edge_rip[i] ? "목표 rip 불일치" : dst != (const UINT8 *)(const void *)t->fn ? "jmp 가 목표를 안 가리킨다" : "목표의 in 사슬에 없다");
    }
    for (UINT32 n = l->in_head; n; ) {
        jit_block_t *a = &g_jit_cache[JL_IDX(n)]; unsigned i = n & 1u; jit_link_t *la = jit_block_link(a);
        if (!a->valid || la->edge_target[i] != JL_NODE(b - g_jit_cache, 0)) jit_strict_die("§link-audit", "in 사슬의 앞 블록이 죽었거나 나를 안 가리킨다");
        n = la->edge_next[i];
    }
}
/* §smc-guard 감사 ④ — 살아 있는 모든 체인 블록(valid · 현 세대 · 코드 있음)에 `jit_link_audit` 을 건다 (어긋나면 거기서 죽는다). */
static UINT32 sg_link_sweep(void)
{
    UINT32 n = 0;
    if (!g_jit_cache) return 0;
    for (UINT32 i = 0; i < g_jit_cache_n; i++) {
        jit_block_t *b = &g_jit_cache[i];
        if (!b->valid || b->gen != g_dc_gen || !b->code_len) continue;
        jit_link_audit(b); n++;
    }
    return n;
}
static void jit_block_link_edge(jit_block_t *a, unsigned i, jit_block_t *t)
{
    jit_link_t *la = jit_block_link(a), *lt = jit_block_link(t);
    if (i >= la->nedge || !la->edge_off[i] || la->edge_target[i]) return;   /* 없는 팔(다른 페이지) · 이미 링크됨 */
    /* ★«찾은 블록이 이 엣지의 목표인가» — 사이에 초인종이 IRQ 를 배달했으면 다음 조회는 ISR 블록을 찾는다 (첫 판이 그렇게
     *   ISR 로 링크해 Win95 가 스스로 껐다).  목표 rip · 같은 물리 페이지 · 같은 모드 셋을 다 본다. */
    if (t->rip != la->edge_rip[i] || ((t->tag ^ a->tag) & ~0xFFFu) != 0u || t->mode != a->mode) { g_jit_edge_nolink++; return; }
    /* ★엣지는 `jmp rel32` 다 — 닿는 것은 §arena-va 의 불변식(아레나 전체가 2 GB 한 덩이)이 보장한다.  닿지 않으면 그 불변식이
     *   깨진 것이다: 조용히 스텁으로 두면 홉마다 C 로 나오는 비용이 아무 표시 없이 쌓인다 (NeoPaint 1.8 배) — 크게 찍고 얼린다.
     *   패치는 안 한다 (잘린 변위로 엉뚱한 곳에 뛴다). */
    {   const UINT8 *site = (const UINT8 *)(const void *)a->fn + la->edge_off[i];
        INT64 rel = (INT64)(UINTN)t->fn - (INT64)(UINTN)(site + 4);
        if (rel != (INT64)(INT32)rel) {
            static UINT64 far_n;
            if (far_n++ == 0)
                serial_printf("[jit] ★★§arena-va: 엣지가 rel32 로 안 닿는다 — %lx → %lx (아레나 %lx..%lx) — 블록이 아레나 밖에 있다\n",
                              (UINT64)(UINTN)site, (UINT64)(UINTN)t->fn, (UINT64)(UINTN)g_jit_arena_va,
                              (UINT64)(UINTN)(g_jit_arena_va + g_jit_arena_cap));
            jit_strict_die("§arena-va", "엣지 rel32 범위 밖");
            return; } }
    jit_edge_patch(a, i, (const UINT8 *)(const void *)t->fn);
    la->edge_target[i] = JL_NODE(t - g_jit_cache, 0);
    la->edge_next[i]   = lt->in_head;
    lt->in_head        = JL_NODE(a - g_jit_cache, i);
    g_jit_edge_links++;
}

/* ★§link-now — 미링크 엣지로 나온 블록을 드라이버가 C 로 돌려보내지 않는다: 보통 홉으로 조회하고, 맞으면 그 자리에서 이 함수를
 *   불러 곧장 링크한다 (네이티브 루프를 안 떠나는 C 호출 — TLB 채우기와 같은 규약).  판정·패치는 `jit_block_link_edge` 한 곳.
 *   거절(목표 불일치 — 그 사이 IRQ 등)은 다음 통과가 다시 부른다 (비용은 함수 호출 한 번).  `g_jit_lq_pend` = 1 + 엣지 번호
 *   (0 = 없음) — 드라이버 진입이 지운다.  ★첫 판(§link-queue)은 링에 적고 다음 C 진입에서 링크했는데, 링크가 늦고 홉마다 타는
 *   분기 둘이 더해져 Quake 가 3.5 % 느려졌다 (2026-10-03 이분). */
static UINT64 g_jit_lq_pend;
JIT_ABI static void jit_drv_link_now(jit_block_t *a, jit_block_t *t)
{
    JIT_XMM_GUARD();                                      /* §xmm-res — 번역 코드가 부르는 C 입구 */
    const UINT64 e1 = g_jit_lq_pend;
    g_jit_lq_pend = 0;
    g_jit_lq_recs++;
    if (!e1 || !a || !a->valid || a->gen != g_dc_gen || !a->code_len) return;   /* 앞 블록이 그 사이 죽었다 (자기 수정 등) */
    if (!t->valid || t->gen != g_dc_gen || !t->code_len) return;
    jit_block_link_edge(a, (unsigned)(e1 - 1u), t);
}

/* ★§fault-hop — 낸 코드가 무장한 폴트(`je_raise_fault` → epilogue(k))로 나온 블록을 드라이버가 C 로 돌려보내지 않는다:
 *   여기서 C 디스패처와 «같은» 정리(SP 되돌림 → 폴트 명령으로 rip → `jit_deliver_fault`)를 하고, 전달되면 모드를 더럽혀
 *   드라이버가 `mode_entry` 로 홉한다 (§flat-hop 과 같은 합류).  Win3.1 386 확장의 V86 콜백(`ARPL` #UD)이 C 진입의 98 %
 *   였다 (2026-10-11 실측) — 진입마다 FPU 내리고 올리기·디스패처 장부를 치르던 왕복이다.
 * ★C 가 따로 보는 것이 하나라도 서 있으면 손대지 않고 0 (= OUT, C 가 오늘처럼 한다): 자기 수정·side-exit·걸친 꼬리·
 *   걷기 폴트(#PF·#GP — 그쪽 전달은 다른 겹이다).  ★전달이 안 되면(모델 밖 게이트 등) 폴트를 다시 무장하고 0 — C 가 같은
 *   정리를 다시 해도 같은 값이다 (rip 은 절대값 · SP 되돌림은 한 번 소비). */
JIT_ABI static UINT32 jit_drv_fault(jit_cpu_t *c)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    const jit_block_t *b = jit_vcpu_of(c)->cur;
    UINT32 raw = jit_vcpu_of(c)->exit_raw, done = JIT_RET_DONE(raw);
    if (!b || JIT_RET_KIND(raw) != JIT_RET_KIND_PLAIN || done >= b->ninsn) return 0u;
    if (!g_jit_fault.active || g_selfmod_hit || g_jit_side_exit || g_jit_straddle_fail || g_pgflt_set || g_pmflt_set) return 0u;
    UINT8 vec = g_jit_fault.vec; INT32 err = g_jit_fault.err;
    jit_sp_undo_settle(c, done, b->ninsn);
    jit_advance_rip(c, b, jit_block_cum(b)[done], b->mode);
    if (!jit_deliver_fault(c->hv, c)) { g_jit_fault.active = 1; g_jit_fault.vec = vec; g_jit_fault.err = err; return 0u; }
    c->jit_mode_dirty = 1u;
    /* ★이탈값을 RIPSET 으로 바꿔 둔다 — 홉이 `mode_entry` 의 그림자·TF·초인종에서 OUT 하면 C 는 «나온 블록» 을 이 블록으로
     *   읽는다.  폴트 bail 값이 남아 있으면 C 가 rip 을 이 블록 기준으로 다시 전진시켜 핸들러 주소를 덮는다.
     *   RIPSET = 「rip 은 이미 정해졌다 · 모드 더러움 · 경계로」 (C 의 그 갈래). */
    jit_vcpu_of(c)->exit_raw = JIT_RET(done, JIT_RET_KIND_RIPSET);
    g_jit_drv_fault_hops++;
    return 1u;
}

JIT_ABI static UINT64 jit_drv_translate(jit_cpu_t *c, UINT32 gpa, UINT32 off);   /* §drv-xlate — 정의는 미스 처리 (`jit_miss_build`) 곁 */
#include "jit_driver.inc"   /* ★네이티브 드라이버 + §abs32 검사 (jit_init 이 부른다) */

/* ══ ★§straddle-tail — 걸친 블록의 꼬리 바이트 검사 (마지막 명령 «앞») ══════════════════════════════════════
 *
 * 페이지를 걸치는 명령은 블록의 마지막이고(번역 루프의 `stay in page`), 꼬리 = 그 명령의 뒷부분 1~14 바이트다.  꼬리
 * 바이트에 기대는 명령은 이것 하나라, 실행 직전에 «지금 매핑으로 읽은 꼬리» 가 번역 때 바이트와 같은지만 보면
 * 진입 뒤의 매핑 변화·블록 안 쓰기(SMC) 둘 다 덮인다 — 앞 명령들은 시작 페이지 안이라 키·스탬프가 지킨다.
 * 같으면 매핑이 바뀌었어도 실행할 코드가 같으니 옳다.
 *   · 괄호(`je_eflags_save_n` … `je_eflags_restore_sahf`)로 감싼다 — 걸친 블록에만 드는 비용이라 평범한 ALU 로 쓴다.
 *   · 호스트 주소: 페이징이면 주 TLB 히트(드라이버 조회와 같은 조건 — A 빚짐이면 PTE 되읽기), 아니면 guest_pages.
 *     못 얻으면 집을 내리고 C `xlate`(`jit_straddle_tail_host`) — NULL 이면 틀림으로 본다 (다시 번역하면서 페치가 폴트한다).
 *   · 틀리면: 괄호를 풀고 `g_jit_straddle_fail = 1`, 산 플래그를 파일로, 이 명령 앞까지(`k`) 커밋하고 나간다.  C 가 그
 *     블록을 버리고 이 rip 에서 다시 번역한다.
 * 스크래치: RSI · RDI · R9 · R10 · R11 (집·RBP 는 안 건드린다). */
JIT_ABI static UINT8 *jit_straddle_tail_host(jit_cpu_t *c, UINT32 lin)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    UINT32 pa, pg;
    if (!xlate(c, lin, 1, &pa)) return (UINT8 *)0;
    pg = pa >> 12;
    if (pg >= g_guest_num_pages || !guest_pages[pg]) return (UINT8 *)0;
    return guest_pages[pg];
}
static void jit_emit_straddle_check(jit_emit_t *e, UINT32 k, UINT32 lin_off, const UINT8 *tb, UINT32 tn)
{
    const int CS_BASE = (int)offsetof(jit_cpu_t, seg) + VM_SEG_CS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base);
    jd_outs_t slow; slow.n = 0;
    UINT32 fail[8]; unsigned nf = 0, i;
    UINT32 nopg, have_j, have_at, ok;
    UINT8  hs_ok;
    je_eflags_save_n(e);
    je_load_d(e, JR_R11, 4, JR_BASE, CS_BASE);
    je_alu_ri(e, JALU_ADD, 4, JR_R11, lin_off);                                                /* r11d = 꼬리 lin (페이지 첫 바이트) */
    jd_test_m8_i(e, JR_BASE, (int)offsetof(jit_cpu_t, cr0) + 3, 0x80);                        /* CR0.PG */
    nopg = je_jcc_fwd(e, 0x4);
    jd_mov_rr32(e, JR_R9, JR_R11); je_shift_ri(e, 5, 4, JR_R9, 12);                           /* r9d = pg */
    je_tlb_slot_pg(e, JR_R10, JR_R9);                                                          /* §tlb-hash */
    jd_add_r64_abs(e, JR_R10, (UINT64)(UINTN)&g_tlb_base);                                    /* r10 = &g_tlb[i] (§tlb-ctx — 플래그는 죽었다: 다음이 cmp) */
    jd_cmp_m8_i(e, JR_R10, (int)offsetof(tlb_ent_t, valid), 0);    jd_out(e, &slow, 0x4);
    je_alu_rm(e, JALU_CMP, 4, JR_R9, JR_R10, (int)offsetof(tlb_ent_t, tag)); jd_out(e, &slow, 0x5);
    jd_cmp_m8_i(e, JR_R10, (int)offsetof(tlb_ent_t, large), 0);    jd_out(e, &slow, 0x5);
    jd_cmp_m64_i8(e, JR_R10, (int)offsetof(tlb_ent_t, hostpg), 0); jd_out(e, &slow, 0x4);
    jd_cmp_m8_i(e, JR_R10, (int)offsetof(tlb_ent_t, accessed), 0);
    {   UINT32 fresh = je_jcc_fwd(e, 0x5);                                                     /* A 빚짐 → PTE 되읽기 (드라이버와 같다) */
        je_load_d(e, JR_RSI, 4, JR_R10, (int)offsetof(tlb_ent_t, pte_a));
        jd_mov_rr32(e, JR_R9, JR_RSI); je_shift_ri(e, 5, 4, JR_R9, 12);
        jd_mov_r64_abs(e, JR_RDI, (UINT64)(UINTN)&g_guest_num_pages);
        je_alu_rr(e, JALU_CMP, 8, JR_R9, JR_RDI); jd_out(e, &slow, 0x3);
        jd_mov_r64_abs(e, JR_RDI, (UINT64)(UINTN)&guest_pages);
        jd_load_idx8_64(e, JR_RDI, JR_RDI, JR_R9);
        je_test_rr(e, 8, JR_RDI, JR_RDI); jd_out(e, &slow, 0x4);
        je_alu_ri(e, JALU_AND, 4, JR_RSI, 0xFFFu);
        jd_load_idx1_32(e, JR_RSI, JR_RDI, JR_RSI);                                            /* esi = PTE */
        je_test_ri(e, 4, JR_RSI, 1u); jd_out(e, &slow, 0x4);
        je_alu_ri(e, JALU_AND, 4, JR_RSI, 0xFFFFF000u);
        je_alu_rm(e, JALU_CMP, 4, JR_RSI, JR_R10, (int)offsetof(tlb_ent_t, frame)); jd_out(e, &slow, 0x5);
        je_patch_fwd(e, fresh); }
    je_load_d(e, JR_R9, 8, JR_R10, (int)offsetof(tlb_ent_t, hostpg));                         /* r9 = 호스트 페이지 */
    have_j = je_jmp_fwd(e);
    je_patch_fwd(e, nopg);                                                                     /* 페이징 없음: gpa = lin & A20 */
    jd_mov_rr32(e, JR_R9, JR_R11); jd_and_r32_abs(e, JR_R9, (UINT64)(UINTN)&g_a20_mask); je_shift_ri(e, 5, 4, JR_R9, 12);
    jd_mov_r64_abs(e, JR_RDI, (UINT64)(UINTN)&g_guest_num_pages);
    je_alu_rr(e, JALU_CMP, 8, JR_R9, JR_RDI); jd_out(e, &slow, 0x3);
    jd_mov_r64_abs(e, JR_RDI, (UINT64)(UINTN)&guest_pages);
    jd_load_idx8_64(e, JR_R9, JR_RDI, JR_R9);
    je_test_rr(e, 8, JR_R9, JR_R9); jd_out(e, &slow, 0x4);
    je_patch_fwd(e, have_j);
    have_at = e->len;                                                                          /* HAVE: r9 = 꼬리 페이지의 호스트 주소 */
    {   /* 꼬리 바이트 대조 — 폭 8·4·2·1 로 «앞 한 번 + 뒤 한 번» (겹쳐 읽기: 꼬리 밖은 안 읽는다) */
        UINT32 w = tn >= 8u ? 8u : tn >= 4u ? 4u : tn >= 2u ? 2u : 1u, offs[2], no = 0, q;
        offs[no++] = 0u; if (tn > w) offs[no++] = tn - w;
        for (q = 0; q < no; q++) {
            UINT64 v = 0; UINT32 b_;
            for (b_ = 0; b_ < w; b_++) v |= (UINT64)tb[offs[q] + b_] << (8u * b_);
            if (w == 8u) je_movabs(e, JR_R10, v); else je_mov_imm(e, JR_R10, (UINT32)v);
            je_alu_rm(e, JALU_CMP, (UINT8)w, JR_R10, JR_R9, (int)offs[q]);
            fail[nf++] = je_jcc_fwd(e, 0x5);
        }
    }
    je_eflags_restore_sahf(e);
    ok = je_jmp_fwd(e);
    hs_ok = e->host_stack;                                                                     /* ★정상 갈래의 괄호 깊이 — 실패 갈래는 안 돌아온다 */
    /* SLOW: C xlate (집을 내렸다 되올린다 — C 가 caller-saved 를 깬다) */
    for (i = 0; i < slow.n; i++) je_patch_fwd(e, slow.at[i]);
    {   BOOLEAN hl_ = e->homes_live ? TRUE : FALSE;           /* ★`je_flush_homes` 가 비트를 내린다 — 들어온 값으로 되올린다 */
        if (hl_) je_flush_homes(e);
        je_mov_rr64(e, JR_RDI, JR_BASE);
        jd_mov_rr32(e, JR_RSI, JR_R11);
        je_movabs(e, JR_RAX, JIT_C_ADDR(jit_straddle_tail_host));
        je_call_reg(e, JR_RAX);
        je_mov_rr64(e, JR_R9, JR_RAX);
        if (hl_) je_load_homes(e);
        e->homes_live = hl_; }
    je_test_rr(e, 8, JR_R9, JR_R9);
    jd_jcc_back(e, 0x5, have_at);                                                              /* 얻었다 → HAVE */
    /* FAIL: 괄호를 풀고, 표식, 산 플래그를 파일로, 이 명령 앞까지 커밋하고 나간다 */
    for (i = 0; i < nf; i++) je_patch_fwd(e, fail[i]);
    je_eflags_restore_sahf(e);
    jd_mov_abs8_i(e, (UINT64)(UINTN)&g_jit_straddle_fail, 1u);
    jb_flags_merge(e);                                                         /* 명령 경계: 언제나 LIVE */
    je_epilogue(e, k);
    e->host_stack = hs_ok;                                                                     /* 갈래마다 한 번씩 푼 괄호를 방출기는 두 번 셌다 */
    je_patch_fwd(e, ok);
}

/* ══ ★§blkring-stub — 블록 머리에서 트레이스 링 한 줄 (2026-09-21, 사용자 설계) ════════════════
 *
 * 체인 인라이닝 뒤 C 디스패치는 체인 안의 블록을 못 본다(한 줄 = C 진입).  그래서 링은 «블록의 것»
 * 이어야 하고, 블록이 스스로 적는다: 머리에 `mov esi, lin ; call qword [abs32 stub]`(11 B, 노브가
 * 있을 때만).  스텁은 **플래그도 집도 안 건드린다** — mov/lea/movzx/jrcxz/jmp/ret 뿐.  되감기의
 * 분기는 초인종 판(§doorbell-jrcxz)처럼 ECX 의 집을 스크래치에 옮기고 «남은 칸» 을 RCX 로 내려
 * `jrcxz` 로 가른다.  진입 RSP ≡ 0(드라이버 `call [b.fn]`) → call 로 ≡ 8, 스택은 안 쓴다.
 * 레코드 20 B = lin(u32)·cs(u16)·sp(u16)·eax·ecx·edx — blkring.c 의 `blkrec_t` 와 같은 자리.
 *     mov  r8, rcx                 ; ECX 집 대피
 *     mov  rcx, [left]             ; 남은 칸
 *     jrcxz WRAP
 *   CONT:
 *     lea  rcx, [rcx-1]  ; mov [left], rcx
 *     mov  rdi, [ptr]
 *     mov  [rdi+0], esi  ; lin (호출자가 esi 에 실었다)
 *     movzx r9d, word [rbp+CS.selector] ; mov [rdi+4], r9w
 *     mov  r9d, [rbp+gpr[4]]            ; mov [rdi+6], r9w    ; sp 하위 16
 *     mov  [rdi+8], eax ; mov [rdi+12], r8d ; mov [rdi+16], edx
 *     lea  rdi, [rdi+20] ; mov [ptr], rdi
 *     mov  r9, [n] ; lea r9, [r9+1] ; mov [n], r9
 *     mov  rcx, r8 ; ret
 *   WRAP: mov rcx, SLOTS ; movabs rdi, base ; mov [ptr], rdi ; jmp CONT
 * 블록 안 되돌기는 목적지가 어느 명령이든(첫 명령 포함) 머리 «앞» 으로는 안 돌아오므로 회전은 안 잡히고
 * «진입마다 한 줄» 이다 — 잡으려면 착지 hoff[k] 에도 호출을 두면 되지만 안 한다 (블록 안 루프는 trivial). */
static UINT8 *g_blkring_stub;                    /* RWX 페이지의 스텁 (abs32 로 부른다) */
static void jit_build_blkring_stub(void)
{
    if (!g_blkring_on) return;
    UINT64 a_left = (UINT64)(UINTN)&g_blk_left, a_ptr = (UINT64)(UINTN)&g_blk_ptr, a_n = (UINT64)(UINTN)&g_blk_n;
    UINT8 *page = (UINT8 *)(UINTN)pmm_alloc_pages(1u);
    /* 페이지 자체는 어디든 된다 — 블록은 «포인터 슬롯»(전역 g_blkring_stub, abs32)을 거쳐 간접 호출한다.
     * abs32 로 직접 짚는 것은 전역 셋(left·ptr·n)과 그 슬롯뿐이다. */
    if (!page || a_left >= 0x80000000ull || a_ptr >= 0x80000000ull || a_n >= 0x80000000ull
        || (UINT64)(UINTN)&g_blkring_stub >= 0x80000000ull) {
        serial_printf("[blkring] 스텁을 못 굽는다 (전역이 2 GB 위: left=%p ptr=%p n=%p slot=%p) — 링 OFF\n",
                      (void *)(UINTN)a_left, (void *)(UINTN)a_ptr, (void *)(UINTN)a_n, (void *)&g_blkring_stub);
        g_blkring_on = FALSE; return;
    }
    jit_emit_t e; __builtin_memset(&e, 0, sizeof e); e.buf = page; e.cap = 4096u;
    const int CS_SEL = (int)offsetof(jit_cpu_t, seg) + VM_SEG_CS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, selector);
    const int GPR4   = (int)offsetof(jit_cpu_t, gpr) + 4 * 8;
    je_mov_rr64(&e, JR_R8, JR_RCX);                               /* mov r8, rcx            */
    jd_mov_r64_abs(&e, JR_RCX, a_left);                           /* mov rcx, [left]        */
    UINT32 s_wrap = je_jrcxz_fwd(&e);                             /* jrcxz WRAP             */
    UINT32 cont = e.len;                                          /* CONT:                  */
    je_lea_d64(&e, JR_RCX, JR_RCX, -1);                           /* lea rcx, [rcx-1]       */
    jd_mov_abs_r64(&e, a_left, JR_RCX);                           /* mov [left], rcx        */
    jd_mov_r64_abs(&e, JR_RDI, a_ptr);                            /* mov rdi, [ptr]         */
    je_store_d(&e, JR_RSI, 4, JR_RDI, 0);                         /* mov [rdi+0], esi       */
    je_loadzx16(&e, JR_R9, JR_BASE, CS_SEL);                      /* movzx r9d, [cs.sel]    */
    je_store_d(&e, JR_R9, 2, JR_RDI, 4);                          /* mov [rdi+4], r9w       */
    je_load_d(&e, JR_R9, 4, JR_BASE, GPR4);                       /* mov r9d, [gpr4]        */
    je_store_d(&e, JR_R9, 2, JR_RDI, 6);                          /* mov [rdi+6], r9w       */
    je_store_d(&e, JR_RAX, 4, JR_RDI, 8);                         /* mov [rdi+8], eax       */
    je_store_d(&e, JR_R8, 4, JR_RDI, 12);                         /* mov [rdi+12], r8d      */
    je_store_d(&e, JR_RDX, 4, JR_RDI, 16);                        /* mov [rdi+16], edx      */
    je_lea_d64(&e, JR_RDI, JR_RDI, 20);                           /* lea rdi, [rdi+20]      */
    jd_mov_abs_r64(&e, a_ptr, JR_RDI);                            /* mov [ptr], rdi         */
    jd_mov_r64_abs(&e, JR_R9, a_n);                               /* mov r9, [n]            */
    je_lea_d64(&e, JR_R9, JR_R9, 1);                              /* lea r9, [r9+1]         */
    jd_mov_abs_r64(&e, a_n, JR_R9);                               /* mov [n], r9            */
    je_mov_rr64(&e, JR_RCX, JR_R8);                               /* mov rcx, r8            */
    je_u8(&e, 0xC3);                                              /* ret                    */
    je_patch_fwd8(&e, s_wrap);                                    /* WRAP:                  */
    je_movabs(&e, JR_RCX, blkring_slots());                       /* mov rcx, SLOTS         */
    je_movabs(&e, JR_RDI, (UINT64)(UINTN)blkring_base());         /* movabs rdi, base       */
    jd_mov_abs_r64(&e, a_ptr, JR_RDI);                            /* mov [ptr], rdi         */
    jd_jmp_back(&e, cont);                                        /* jmp CONT               */
    if (e.overflow) jit_strict_die("blkring 스텁", "페이지가 찼다");
    g_blkring_stub = page;
    serial_printf("[blkring] 스텁 %u B @ %p — 블록 머리 11 B (mov esi,lin ; call [abs32])\n", (UINT64)e.len, (void *)page);
}
/* 블록 머리 — 스텁 호출.  `call qword [abs32]` = FF 14 25 disp32 (SIB 절대). */
static void jit_emit_blkring_head(jit_emit_t *e, UINT32 lin)
{
    if (!g_blkring_stub) return;
    je_u8(e, 0xBE); je_u32(e, lin);                               /* mov esi, imm32         */
    je_u8(e, 0xFF); je_u8(e, 0x14); je_u8(e, 0x25); je_u32(e, (UINT32)(UINTN)&g_blkring_stub);   /* call qword [&stub] */
}
/* ★§icnt (12-05) — JIT_ICNT=1: 게스트 명령 수 «하나의» 전역 계수 (Hybrid k 측정용 · DESIGN-HYBRID §5.25 뒤).  블록 머리에
 *   `mov r9,[&g_jit_icnt] ; lea r9,[r9+N] ; mov [&g_jit_icnt],r9` (플래그 불변 · R9 는 머리에서 빈다 — jprof 와 같은 꼴).  N = 블록의 명령 수 —
 *   번역이 끝나 알게 된 뒤 e.buf 에 써 넣는다 (jit_translate_body · 놓기 직전).  일찍 나가는 블록도 N 을 다 센다 (근사). */
UINT64 g_jit_icnt;
int    g_icnt_on;
static UINT32 jit_emit_icnt_head(jit_emit_t *e)
{
    const UINT32 a = (UINT32)(UINTN)&g_jit_icnt;
    je_u8(e, 0x4C); je_u8(e, 0x8B); je_u8(e, 0x0C); je_u8(e, 0x25); je_u32(e, a);    /* mov r9, [&icnt] */
    je_u8(e, 0x4D); je_u8(e, 0x8D); je_u8(e, 0x89);                                  /* lea r9, [r9+disp32] */
    const UINT32 at = e->len; je_u32(e, 0u);                                          /*   disp32 = N (나중에) */
    je_u8(e, 0x4C); je_u8(e, 0x89); je_u8(e, 0x0C); je_u8(e, 0x25); je_u32(e, a);    /* mov [&icnt], r9 */
    return at;
}
static void jit_emit_jprof_head(jit_emit_t *e, UINT32 ent)
{
    const UINT32 a_h = ent + (UINT32)offsetof(jprof_ent_t, hits);
    je_u8(e, 0xC7); je_u8(e, 0x04); je_u8(e, 0x25); je_u32(e, (UINT32)(UINTN)&g_jprof_cur); je_u32(e, ent);   /* mov dword [cur], &칸 */
    je_u8(e, 0x4C); je_u8(e, 0x8B); je_u8(e, 0x0C); je_u8(e, 0x25); je_u32(e, a_h);                          /* mov r9, [&hits] */
    je_u8(e, 0x4D); je_u8(e, 0x8D); je_u8(e, 0x49); je_u8(e, 0x01);                                          /* lea r9, [r9+1] */
    je_u8(e, 0x4C); je_u8(e, 0x89); je_u8(e, 0x0C); je_u8(e, 0x25); je_u32(e, a_h);                          /* mov [&hits], r9 */
}


/* ══ §block-abi — 블록은 «전부 클로버» 다 (docs/cpu/dsl/DESIGN-RESIDENCY.md §2) ═══
 *
 * 블록을 SysV 함수 포인터로 부르면 블록이 쓰는 callee-saved(R12–R15·RBP·RBX)를
 * **블록마다** push/pop 해야 한다.  그 비용(레지스터당 메모리 op 2)이 잔류가 아끼는
 * 레지스터 파일 왕복(블록당 1.84)과 같은 자릿수라 «블록 단위 보존» 은 순이득이
 * 0 이하다.  ∴ 보존은 **체인 단위**다: 여기 inline asm 이 «블록이 아무거나 깨뜨린다»
 * 고 gcc 에 말하고, gcc 는 그 보존을 이 함수를 품는 `jit_run_block` 의 프롤로그/
 * 에필로그로 끌어올린다 (gcc 13.3/-O2 실측 — push 6 이 함수 머리로 간다).
 * ★그래서 `jit_run_one` 은 **반드시 인라인**이다 (`always_inline`) — 안 되면 보존이
 *   `jit_run_one` 마다, 즉 블록마다 돌아온다.
 * ★오늘 블록은 RBX 만 쓰고 스스로 보존한다(`push rbx … pop rbx`).  클로버 선언은
 *   보수적일 뿐 동작을 안 바꾼다 — 바뀌는 것은 «앞으로 블록이 R12–R15/RBP 를 마음대로
 *   써도 된다» 는 계약이다.
 * ★RSP 정렬은 오늘과 같다: 호출이 있는 함수 본문에서 gcc 는 RSP 를 16 정렬로 두고,
 *   `call` 뒤 ≡8, 블록의 `push rbx` 가 0 으로 맞춘다.  `jit_run_block` 머리의 1 회
 *   자가검사(§block-abi-check)가 그 전제를 «본다».
 * ★`fn` 은 클로버 목록 밖의 레지스터에만 앉을 수 있으므로 RAX 다 (`call *%rax` —
 *   `je_call_reg` 와 같은 관용구).  RDI = c 는 SysV 첫 인자 그대로. */
/* ★★C 축의 «트램펄린» (드라이버 없이 블록 하나를 부르는 길: `JIT_LINK=0` 대조군 · cap=1 스텝 ·
 *   디버그 축).  블록 ABI(`jit_emit.h` §block-abi)가 요구하는 것을 여기서 한다: RBP = c · load-8 · RSP ≡ 0 으로 진입 ·
 *   돌아오면 flush-8.  이탈값은 **ESI**.  `fn` 은 컴파일러가 클로버 밖 레지스터(RSI 뿐)에 두므로 맨 먼저 R11 로 옮긴다. */
/* ★§prc-k — proc 안에서 난 bail 은 k 가 표지(JIT_K_RT)다: 블록이 부른 바깥 proc 자리의 반환 주소(공용 출구가 `bail_ret` 에 적었다)로
 *   블록 트레일러 끝의 «proc 호출 자리 표» 에서 진짜 k 를 찾아 이탈값을 고친다.  블록 코드에는 아무것도 없다 (자리가 k 를 안 적는다).
 *   §pacer — 표지 출구는 사이클을 못 실었다: 드라이버 판은 여기서 청구하고, 트램펄린 판은 이탈값의 칸에 싣는다 (뒤 `jit_pace_charge`). */
static const jit_prcsite_t *jit_block_prc(const jit_block_t *b, unsigned *n)
{
    const UINT8 *p = (const UINT8 *)(const void *)jit_block_link(b) + sizeof(jit_link_t);
    if (g_stub_base) p += 4u + (UINT32)*(const UINT16 *)(const void *)p * (UINT32)sizeof(jit_stssite_t);
    *n = *(const UINT16 *)(const void *)p;
    return (const jit_prcsite_t *)(const void *)(p + 4);
}
_Static_assert(__builtin_offsetof(jit_vcpu_t, bail_ret) == __builtin_offsetof(jit_vcpu_t, exit_rsp) + 8u, "§prc-k — 공용 출구가 bail_ret 을 exit_rsp+8 로 적는다");
static UINT32 jit_bail_k_fix(jit_cpu_t *c, const jit_block_t *b, UINT32 raw, BOOLEAN driver)
{
    unsigned n, q;
    const jit_prcsite_t *t;
    UINT64 off;
    UINT32 k;
    if (JIT_RET_DONE(raw) != JIT_K_RT) return raw;
    t = jit_block_prc(b, &n);
    off = jit_vcpu_of(c)->bail_ret - (UINT64)(UINTN)b->fn;
    for (q = 0; q < n; q++) if ((UINT64)t[q].ret == off) break;
    if (q == n) {
        serial_printf("[jit] ★§prc-k: 표지 k 의 bail 인데 블록(%x)의 proc 호출 자리 표에 반환 주소 +%lx 가 없다 (자리 %u)\n",
                      (UINT64)b->tag, off, (UINT64)n);
        jit_strict_die("§prc-k", "proc 안 bail 의 k 를 못 찾았다");
        return raw;
    }
    k = t[q].k;
    raw = (raw & ~0x7FFu) | k;
    if (g_jit_sp_undo.valid && g_jit_sp_undo.k == JIT_K_RT) g_jit_sp_undo.k = k;   /* §sp-undo — proc 판이 표지 k 로 적은 기록 */
    {   static UINT64 n_; UINT64 p10_ = 1;                                       /* 이정표 — 10 의 거듭제곱마다 (경로가 실제로 타는지) */
        ++n_; while (p10_ < n_) p10_ *= 10u;
        if (p10_ == n_) engine_log("[jit] §prc-k: proc 안 bail 의 k 를 표에서 찾았다 %lu 회 (블록 %x · k %u)\n", n_, (UINT64)b->tag, (UINT64)k); }
    {   const UINT16 *cy = jit_block_cyc(b);
        if (cy) { if (driver) c->cyc_left -= cy[k]; else raw |= (UINT32)cy[k] << JIT_RET_CYC_SHIFT; } }
    return raw;
}
/* §jit-abi — the block (and the SysV helpers it calls) may clobber every XMM — name them all on every host.
 * ★(§xmm-r0, 2026-11-28) Linux used to give no list on the grounds that SysV callers keep nothing in XMM across a
 *   call — but the call is inside this asm, so gcc does not see it as one and may keep a value in XMM across the
 *   statement.  Since §xmm-r0 the SSE entry no longer saves the host XMM either, so the list is the whole contract. */
#define JIT_CALL_XMM_CLOBBERS , "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", \
                                "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"
static inline __attribute__((always_inline)) UINT32 jit_call_block(jit_fn fn, jit_cpu_t *c)
{
    UINT32 raw; jit_cpu_t *cc = c;
    __asm__ volatile(
        "mov %[fn], %%r11\n\t"
        "mov %%rdi, %%rbp\n\t"
        /* ★§flags-resident — 블록 진입 계약: 호스트 EFLAGS = 게스트 산술 플래그 (`je_load_flags` 와 같은 모양:
         *   OF 는 bt+adc, 나머지 다섯은 sahf).  집을 올리기 «전» 에 — AL/AH 를 쓴다.  뒤는 전부 mov·lea 라 안 깨진다. */
        "btl $11, %c[rfl](%%rbp)\n\t" "mov $0x7f, %%al\n\t" "adc $0, %%al\n\t"
        "mov %c[rfl](%%rbp), %%ah\n\t" "sahf\n\t"
        "mov 0(%%rbp), %%eax\n\t"  "mov 8(%%rbp), %%ecx\n\t"  "mov 16(%%rbp), %%edx\n\t"  "mov 24(%%rbp), %%ebx\n\t"
        "mov 32(%%rbp), %%r12d\n\t" "mov 40(%%rbp), %%r13d\n\t" "mov 48(%%rbp), %%r14d\n\t" "mov 56(%%rbp), %%r15d\n\t"
        "lea -16(%%rsp), %%r10\n\t" "mov %%r10, %c[ers](%%rbp)\n\t"   /* §exit-rsp — 블록 진입 RSP (lea −8 · call 뒤) */
        "lea -8(%%rsp), %%rsp\n\t"
        "call *%%r11\n\t"
        "add $8, %%rsp\n\t"
        "mov %%rax, 0(%%rbp)\n\t"  "mov %%rcx, 8(%%rbp)\n\t"  "mov %%rdx, 16(%%rbp)\n\t"  "mov %%rbx, 24(%%rbp)\n\t"
        "mov %%r12, 32(%%rbp)\n\t" "mov %%r13, 40(%%rbp)\n\t" "mov %%r14, 48(%%rbp)\n\t" "mov %%r15, 56(%%rbp)\n\t"
        : "=S"(raw), "+D"(cc)
        : [fn]"r"(fn), [rfl]"i"(offsetof(jit_cpu_t, rflags)), [ers]"i"(JIT_EXIT_RSP_DISP)
        : "rax", "rbx", "rcx", "rdx", "r8", "r9", "r10", "r11",
          "r12", "r13", "r14", "r15", "rbp", "memory", "cc" JIT_CALL_XMM_CLOBBERS);
    /* §xmm-res — 블록이 C 로 돌아왔다: 상주한 게스트 XMM 을 내린다.  ★`cc` 가 아니라 `c` — 블록은 RDI 를 마음대로 쓰므로 asm 의
     *   `"+D"(cc)` 는 돌아온 뒤 쓰레기다 (예전엔 아무도 안 읽었다). */
    (void)cc;
    if (__builtin_expect(c->xmm_res, 0)) jit_xmm_spill_c(c, 0u);
    return raw;
}
/* 드라이버 축이 «지금» 열려 있나 — 체인 진입마다 센다 (bisect 예산·markverify 는 런타임에 서므로 init 때 못 정한다). */
static inline BOOLEAN jit_driver_now(void)
{
    return g_jit_link_on && !jit_in_markverify();   /* §xcount — 이분 예산은 체인을 안 끈다 */
}


/* ★§link census (JIT_STATS) — 드라이버가 «조회» 로 나온 첫 조건을 C 가 **같은 순서로** 다시 본다 (jit_driver.inc 의
 *   조회 절과 한 조건씩 대응).  드라이버가 돌아온 «직후» 에 부른다 — C 의 페치 xlate 가 TLB 를 채우기 전이라
 *   드라이버가 본 상태 그대로다.  C 가 뒤에서 «깨끗한 히트» 로 판정하면 그 사유로 센다 (드라이버가 끊지 않아도
 *   될 자리에서 끊은 이유).  드라이버 바이트는 안 건드린다. */
extern BOOLEAN tlb_victim_has(UINT32 pg);
static UINT8 jit_drv_lookup_why(const jit_cpu_t *c)
{
    UINT32 off = (UINT32)c->rip, lin, gpa;
    UINT8  mode = c->jit_mode;
    if (c->jit_mode_dirty) return 20u;
    if (!(mode & JIT_MODE_IS32)) off &= 0xFFFFu;
    if (off > c->seg[VM_SEG_CS].limit) return 0u;
    lin = off + (UINT32)c->seg[VM_SEG_CS].base; gpa = lin;
    if (c->cr0 & 0x80000000u) {
        UINT32 pg = lin >> 12;
        const tlb_ent_t *t = &g_tlb[TLB_IDX(pg)];
        if (!t->valid)     return tlb_victim_has(pg) ? 18u : 1u;
        if (t->tag != pg)  return tlb_victim_has(pg) ? 19u : 2u;
        if (!t->hostpg)    return 4u;
        if (!t->accessed) {
            UINT32 pp = t->pte_a >> 12, pte;
            if (pp >= g_guest_num_pages) return 5u;
            if (!guest_pages[pp])        return 6u;
            pte = *(const UINT32 *)(const void *)(guest_pages[pp] + (t->pte_a & 0xFFFu));
            if (!(pte & 1u))                          return 7u;
            if ((pte & 0xFFFFF000u) != t->frame)      return 8u;
        }
        gpa = (lin & 0xFFFu) | t->frame;
    }
    gpa &= g_a20_mask;
    {   const jit_block_t *b = &g_jit_cache[JIT_SET_IDX(gpa, mode, off)];
        if (!(b->valid && b->gen == g_dc_gen && b->tag == gpa && b->mode == mode && b->rip == off)
            && (b[1].valid && b[1].gen == g_dc_gen && b[1].tag == gpa && b[1].mode == mode && b[1].rip == off)) b++;   /* 2-way: 드라이버처럼 way0 → way1 */
        UINT32 ln = gpa >> DC_LINE_SHIFT;
        if (!b->valid)            return 9u;
        if (b->gen != g_dc_gen)   return 10u;
        if (b->tag != gpa)        return 11u;
        if (b->mode != mode)      return 12u;
        if (b->rip != off)        return 13u;
        (void)ln;
    }
    return 17u;
}

/* ★§drv-xlate — 조회 미스의 처리 한 벌 (슬롯의 옛 블록 걷기 → 번역 → 등록) — C 조회 (`jit_run_one`) 와 드라이버의 겹 호출
 *   (`jit_drv_translate`) 이 같이 부른다.  반환 = 블록 코드 (NULL = 못 세웠다 — 슬롯은 무효로 남고 사유는 *xend · *fetch_bad).
 *   ★세운 블록이 «한 번만» 도는 판 (SMC 로 못 지킨다 — `sg_block_cacheable`) 이면 `b->valid` 가 0 이다. */
static jit_fn jit_miss_build(vcpu_t *v, jit_cpu_t *c, jit_block_t *b, UINT32 dc_gpa, UINT8 dc_mode, UINT32 dc_off, BOOLEAN is32,
                             UINT8 *xend, UINT32 *fetch_bad)
{
    /* Miss attribution (JIT_STATS / §smc-census): classify BEFORE the evict
     * clobbers b. */
    UINT64 _xo0 = g_xo_on ? tsc_rdtsc() : 0;      /* §xlt-only — 미스 처리 전체 */
    UINT8 miss_smc = 0; UINT32 old_hash = 0;
    UINT8 miss_cls = 0xFF;                       /* §xlate-time: 0 cold / 1 conflict / 2 smc */
    if (g_jit_srchash) {
        if (!b->valid || b->gen != g_dc_gen)             { g_jit_miss_cold++; miss_cls = 0; }
        else if (b->tag != dc_gpa || b->mode != dc_mode) {
            g_jit_miss_conflict++; miss_cls = 1;
            conf_note((UINT32)(b - g_jit_cache), b->tag, dc_gpa);   /* §conflict-census */
        }
        else { g_jit_miss_smc++; miss_smc = 1; miss_cls = 2; old_hash = b->src_hash; }
    }
    /* Evict first: jit_translate writes into b->cum/stamp, so b must not be a
     * live block during translate — and a failed translate must not leave a
     * stale valid block we scribbled on. */
    sg_retire(b);                                 /* §smc-guard — 이 슬롯의 옛 블록이 죽는다 */
    b->valid = 0;
    /* Reclaim the slot's old code region: this block is stale (SMC/gen/
     * conflict) and already ran to completion, so its bytes are free for
     * reuse — often by this very translation (same size class → in place). */
    if (b->code_len) { jit_block_unlink(b); jit_code_free((UINT8 *)(void *)b->fn, b->code_cls); jit_wsite_free(b); b->code_len = 0; }   /* 엣지 되돌리기 먼저 */
    UINT16 ninsn; UINT32 nbytes;
#ifdef JIT_SPEEDTEST
    UINT64 _xt = tsc_rdtsc();
#endif
    /* §xlate-time: 이 미스가 재번역에 «실제로» 쓴 시간. */
    UINT64 _sc0 = (g_xlt_on && miss_cls != 0xFF) ? tsc_rdtsc() : 0;
    UINT64 _xo1 = g_xo_on ? tsc_rdtsc() : 0;
    g_xlate_shadow_entry = (BOOLEAN)(c->int_shadow != 0);   /* §shadow-entry */
    UINT64 _hy0 = __builtin_expect(g_hyb_meter != 0, 0) ? tsc_rdtsc() : 0;   /* §hyb-meter — 번역 시간 (전환 뒤 캐시 상실 비용) */
    jit_fn fn = jit_translate(v, c, b, dc_gpa, dc_mode, is32, &ninsn, &nbytes, xend, fetch_bad);
    if (_hy0) hyb_meter_add_xlate(tsc_rdtsc() - _hy0);
    b->shadow_entry = (UINT8)g_xlate_shadow_entry; g_xlate_shadow_entry = FALSE;
    if (g_xo_on) { g_xo_tr += tsc_rdtsc() - _xo1; g_xo_pre += _xo1 - _xo0; }
#ifdef JIT_SPEEDTEST
    g_jit_cyc_xlate += tsc_rdtsc() - _xt;
#endif
    /* SMC false/real split: identical re-translation (same hash) ⇒ the write
     * landed NEAR the block, not on its bytes — memcmp-revalidation territory.
     * ★b->tag/nbytes/line0 은 아직 «죽은 블록» 의 값이다(대입은 아래) — census 가
     * 겨누는 대상이 바로 그 죽은 블록이라 이 순서에 기대고 있다. */
    /* ★끝 시각은 «한 번만» 읽는다 — census 와 §xlate-time 이 같은 구간을 재야
     * 두 표를 나란히 놓을 수 있다(따로 읽으면 rdtsc 한 번만큼 어긋난다). */
    UINT64 _sc1 = _sc0 ? tsc_rdtsc() : 0;
    if (miss_smc) {
        BOOLEAN smc_false = (fn && b->src_hash == old_hash);
        if (smc_false) g_jit_smc_false++; else g_jit_smc_real++;
    }
    if (g_xlt_on && miss_cls != 0xFF) {
        g_xlt_cyc[miss_cls] += _sc1 - _sc0; g_xlt_n[miss_cls]++;
    }
    if (!fn) return (jit_fn)0;
    UINT32 line0   = dc_gpa >> DC_LINE_SHIFT;
    UINT32 line_hi = (dc_gpa + nbytes - 1) >> DC_LINE_SHIFT;
    UINT32 nl      = line_hi - line0 + 1;
    if (nl > JIT_MAX_LINES) { nl = JIT_MAX_LINES; g_jit_line_clamp++; }  /* §line-clamp */
    b->tag = dc_gpa; b->mode = dc_mode; b->gen = g_dc_gen; b->fn = fn;
    if (g_jprof_on) (void)jprof_slot(dc_gpa, dc_mode, ninsn);   /* JIT_PROF — 칸의 명령 수 */
    b->ninsn = ninsn; b->nbytes = nbytes; b->rip = (UINT32)dc_off; b->nlines = (UINT8)nl;   /* 진입 rip — 블록 키의 항 */
    b->straddle = g_xlate_straddle; b->tail_pg = g_xlate_tail_pg;   /* §straddle-tail */
    b->valid = 1;                                 /* publish last */
    {   /* §perfmap — JIT_PERFMAP=1: /tmp/perf-<pid>.map 에 «호스트 주소 길이 이름» — perf 가 JIT 코드를 게스트 블록 (gpa·모드·명령 수)
         *   으로 찍는다 (JIT_RING0=0 일 때만 의미 — 링 0 VM 안의 코드는 perf 가 못 본다).  코드 자리가 재사용되면 줄이 겹친다. */
        static FILE *pm; static int pm_on = -1;
        if (pm_on < 0) { const char *e = getenv("JIT_PERFMAP"); pm_on = e && *e == '1';
                         if (pm_on) { char fn_[64]; snprintf(fn_, sizeof fn_, "/tmp/perf-%d.map", (int)getpid()); pm = fopen(fn_, "a"); if (!pm) pm_on = 0; } }
        if (pm_on && b->code_len) { fprintf(pm, "%lx %x blk_%08x_m%02x_n%u\n", (unsigned long)(UINTN)(void *)fn, (unsigned)b->code_len,
                                             (unsigned)dc_gpa, (unsigned)dc_mode, (unsigned)ninsn); fflush(pm); }
    }
    if (g_sg_on) sg_register(b);                  /* §smc-guard */
    if (!sg_block_cacheable(b)) { sg_kill_block(b); g_sg_oneshot++; }   /* 보호 못 함 — 이번 한 번만 돈다 */
    if (g_xo_on) { g_xo_miss += tsc_rdtsc() - _xo0; g_xo_n++; }
    g_jit_blocks_built++; g_jit_insn_built += ninsn;
    if (ninsn > g_jit_ninsn_max) g_jit_ninsn_max = ninsn;       /* §no-cap — 실제로 생기는 최장 블록 */
    if (ninsn > 64u) g_jit_blocks_over64++;
    if (__builtin_expect(g_jit_dump_gpa != 0 && dc_gpa == g_jit_dump_gpa, 0)) jit_dump_block(b);
    if (__builtin_expect(g_jit_dump_pgoff != 0, 0) && (dc_gpa & 0xFFFu) == (g_jit_dump_pgoff & 0xFFFu) && dc_gpa >= g_jit_dump_min && g_jit_dump_pgoff_n < 8u) {
        g_jit_dump_pgoff_n++; jit_dump_block(b); }
    return fn;
}
/* ★§drv-xlate — 드라이버 조회의 미스를 C 로 «나가지» 않고 그 자리에서 번역한다 (§link-tlbfill 과 같은 괄호 — 조회 레지스터를 지키고
 *   집을 내린 채 부른다).  홉에서 호스트 플래그는 죽어 있고, 상주 x87 은 번역기 C 가 안 건드린다 (게스트 XMM 은 명령마다의 괄호라
 *   블록 사이에 상주하지 않는다) — C 로 나가 x87 을 내리고 다시 올리는 왕복이 없어진다.
 *   반환 = 새 블록 (드라이버가 히트 자리로 합류) · 0 = 못 세웠다 → OUT, C 가 오늘처럼 한다 (페치 #PF · 번역 공백 → VM · 한 번만 도는 블록).
 *   ★희생 칸이 «방금 나온 앞 블록» (`cur`) 이면 대기 링크 (§link-now) 를 버린다 — 안 버리면 같은 칸의 새 블록에 엣지가 걸린다
 *   (C 조회는 tag · rip 으로 같은 확인을 한다). */
JIT_ABI static UINT64 jit_drv_translate(jit_cpu_t *c, UINT32 gpa, UINT32 off)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    const UINT8 mode = c->jit_mode;
    jit_block_t *const b0 = &g_jit_cache[JIT_SET_IDX(gpa, mode, off)];
    const UINT32 set_ = (UINT32)(b0 - g_jit_cache) >> 1;
    jit_block_t *b;
    if (!b0->valid || b0->gen != g_dc_gen)          b = b0;           /* 넣을 칸 — C 조회와 같은 규칙 */
    else if (!b0[1].valid || b0[1].gen != g_dc_gen) b = b0 + 1;
    else { b = b0 + g_jit_set_next[set_]; g_jit_set_next[set_] ^= 1u; }
    if ((const jit_block_t *)b == jit_vcpu_of(c)->cur) g_jit_lq_pend = 0;
    UINT8 xend; UINT32 fetch_bad = 0;
    if (!jit_miss_build(g_jit_vcpu, c, b, gpa, mode, off, vm_seg_is_32bit(c->seg[VM_SEG_CS]), &xend, &fetch_bad) || !b->valid) return 0u;
    g_jit_drv_xlates++;
    return (UINT64)(UINTN)b;
}

static inline __attribute__((always_inline))
step_res_t jit_run_one(vcpu_t *v, jit_cpu_t *c, UINT32 *done_out, BOOLEAN *chainable)
{
    *chainable = FALSE;
    *done_out  = 0;
    g_jit_vcpu = v;                 /* cache for helpers (PUSH/POP stack-size) */
    /* ★§xcount — 예산 0 = «지금 gcount 에 사건이 걸렸다»(재생 IRQ·트랩).  다음 블록을 «가져오지» 않고 경계로 돌아간다 —
     *   아래 CS 한계 #GP·페치 #PF 는 블록 «밖» 이라 브릿지가 못 막는다.  외부 인터럽트는 명령 경계에서 다음 페치의 폴트보다
     *   먼저 인식된다: 기록 판은 그 경계에서 IRQ 를 받았는데 재생 판이 먼저 페치 #PF 를 배달하면 DESYNC 다
     *   (Win95 페이저가 P 를 끈 KERNEL32 페이지로의 call — 기록 bff6441c · 재생 #PF 입구 c00012b8). */
    if (__builtin_expect(g_xcount_on && c->budget_left == 0, 0)) return STEP_OK;
    /* Key by physical gpa + mode. */
    vm_seg_t cs   = c->seg[VM_SEG_CS];
    BOOLEAN  is32 = vm_seg_is_32bit(cs);
    UINT64   dc_off = is32 ? (c->rip & 0xFFFFFFFFu) : (c->rip & 0xFFFFu);
    /* §cs-limit — 디스패처 loop-top 의 짝(run.c §cs-limit).  체인된 블록은
     * 디스패처를 안 거치므로 여기에도 있어야 한다. ★페이징보다 **먼저** 잰다 —
     * 순서가 벡터를 정한다(#GP(0) vs #PF).  코드 세그먼트는 expand-down 이
     * 불가하니 비교 한 번, limit 은 바이트 단위. */
    if (__builtin_expect(dc_off > (UINT64)cs.limit, 0)) {
        if ((c->cr0 & 1u) && !(c->rflags & RFLAGS_VM)) {
            pm_fault(13, 0);
            if (pm_deliver_fault(v, c) == STEP_OK) return STEP_OK;  /* #GP(0) → handler is next block */
        }
        return STEP_FALLBACK;                                       /* unmodeled → VM raises it */
    }
    UINT32   dc_lin = (UINT32)(cs.base + dc_off);
    UINT32   dc_gpa = dc_lin;
    /* Instruction-fetch #PF check — the SAME check the dispatcher loop-top runs
     * before each block (run.c §fetch-#PF).  A chained block whose page the guest
     * just unmapped (JemmEx/KRNL386 memory management: a code page overlapping its
     * own PT, or a V86 far-jump target it demand-maps) must #PF here so the guest's
     * handler remaps it — NOT execute stale bytes from the not-present physical.
     * Without this the chain silently ran garbage (the win31 V86 far-jump derail).
     * On fault: break the chain, deliver #PF in-jit; the handler runs next. */
    if (c->cr0 & (1ull << 31) && !xlate(c, dc_lin, 1, &dc_gpa)) {
        UINT32 _pfd;
        if (xlate_data(c, dc_lin, 1, FALSE, &_pfd) == PG_FAULT) {
            *chainable = FALSE; *done_out = 0;
            if (pg_deliver_fault(v, c) == STEP_OK) return STEP_OK;  /* #PF delivered → handler is next block */
            return STEP_FALLBACK;                                   /* unmodeled gate → VM redoes it */
        }
    }
    /* ★§mode-word — 키의 모드는 vcpu 가 든 한 바이트다 (jit_engine.h).  더러우면 여기서 한 번 센다;
     *   체인 안에서는 그대로 쓴다.  JIT_STATS 는 매번 재계산과 대조한다 — 훅을 빠뜨린 자리는
     *   «낡은 모드로 도는 것» 이 아니라 여기서 죽는 것으로 드러난다. */
    if (c->jit_mode_dirty) jit_mode_refresh(c);
    else if (g_jit_stats && jit_mode_compute(c) != c->jit_mode) {
        static char why_[64];
        snprintf(why_, sizeof why_, "cached %02x != now %02x", (unsigned)c->jit_mode, (unsigned)jit_mode_compute(c));
        jit_strict_die("모드 워드 낡음", why_);
    }
    UINT8    dc_mode = c->jit_mode;

    jit_block_t *b0 = &g_jit_cache[JIT_SET_IDX(dc_gpa, dc_mode, (UINT32)dc_off)], *b;
#define JIT_KEY_OK(x) ((x)->valid && (x)->gen == g_dc_gen && (x)->tag == dc_gpa && (x)->mode == dc_mode && (x)->rip == (UINT32)dc_off)   /* 진입 rip 도 키 (DESIGN-CHAIN §2-b) */
    BOOLEAN hit = TRUE;
    if (JIT_KEY_OK(b0))          b = b0;
    else if (JIT_KEY_OK(b0 + 1)) b = b0 + 1;
    else {                                               /* 미스 — 넣을 칸: 무효·세대 낡은 칸 먼저, 아니면 번갈아 */
        UINT32 set_ = (UINT32)(b0 - g_jit_cache) >> 1;
        hit = FALSE;
        if (!b0->valid || b0->gen != g_dc_gen)                  b = b0;
        else if (!b0[1].valid || b0[1].gen != g_dc_gen)         b = b0 + 1;
        else { b = b0 + g_jit_set_next[set_]; g_jit_set_next[set_] ^= 1u; }
    }
#undef JIT_KEY_OK
    /* §smc-guard 강제 + 감사(비트 2) — 들어가는 순간 «원본 = 지금 메모리» 를 본다.  1 초 감사로는 늦다 (낡은 코드가 먼저 게스트를
     *   망가뜨리고, 뒤따르는 VM 폴백의 세대 무효화가 증거를 지운다).  드라이버 적중은 여기를 안 지나므로 검증 판은 JIT_LINK=0. */
    if (hit && (g_sg_on & 2) && b->src_len && !exact_bytes_same(b)) {
        serial_printf("[smc-guard] ★낡은 블록에 들어가려 한다 — tag=%08x n=%u rip=%x (원본 ≠ 메모리: 핸들러를 안 거친 쓰기)\n",
                      b->tag, b->nbytes, b->rip);
        jit_strict_die("§smc-guard", "강제 모드 — 낡은 블록 진입");
    }
    if (hit && c->int_shadow && !b->shadow_entry) hit = FALSE;   /* §shadow-entry — 그림자를 안고 들어갈 수 없는 번역: 표시를 켜서 다시 */
    if (g_jit_stats && g_jit_drv_out_lookup) {       /* §link census — 드라이버가 «조회» 로 나온 뒤 C 는 어떻게 봤나 */
        g_jit_drv_out_lookup = FALSE;
        if (!hit) g_jit_drv_out2[0]++;
        else { g_jit_drv_out2[2]++; g_jit_drv_why_n[g_jit_drv_why < JIT_DRV_WHY_N ? g_jit_drv_why : 17u]++;
               g_jit_drv_site_n[g_jit_drv_site & 63u]++; }
    }
    /* §budget-bridge — 캐시된 블록은 그대로 쓴다: 예산 경계는 블록 크기가 아니라 명령마다의
     *   브릿지가 정한다 (옛 «큰 블록 거부·재번역» 은 갔다). */
    if (!hit) {
        UINT8 xend; UINT32 fetch_bad = 0;
        jit_fn fn = jit_miss_build(v, c, b, dc_gpa, dc_mode, (UINT32)dc_off, is32, &xend, &fetch_bad);
        /* §fetch-pf — 첫 명령이 못 읽는 페이지로 들어간다: 번역 실패가 아니라 CPU 가 #PF 를 내는 자리다.
         *   체인·엣지로 닿는 분기 목적지는 디스패처 프롤로그를 안 지나므로 여기서 낸다. */
        if (!fn && xend == JEND_STRADDLE) {
            fetch_pf_t pf = jit_fetch_pf(v, c, fetch_bad);
            if (pf == FETCH_PF_DELIVERED) { *chainable = FALSE; *done_out = 0; return STEP_OK; }
        }
        if (!fn) { if (g_jit_stats) g_jit_untrans++;
            return STEP_FALLBACK; }   /* coverage gap → VM */
    }

    cpw_note_exec(b);                                 /* §page-exec — C 조회로 들어온 페이지 */

    /* (Retired: the old §2.4 inline oracle stepped the JIT on a COPY and
     * byte-compared the JIT block against it.  markverify now runs the diff oracle
     * ON the JIT against the HV golden — a stronger reference than the JIT
     * — so jit_run_one no longer self-checks against a stepped JIT.) */

    /* Execute the native block; it returns the count of fully-committed guest
     * instructions (== ninsn on full success, < ninsn if a memory access bailed).
     * Advance RIP to that instruction boundary; on a bail the JIT then
     * re-executes (and fault-delivers) the faulting instruction. */
#ifdef JIT_SPEEDTEST
    UINT64 _nt = tsc_rdtsc();
#endif
    g_jit_fault.active = 0;
    g_jit_side_exit = 0;                             /* cleared; an I/O side-exit sets it */
    jit_vcpu_of(c)->cur = b; g_selfmod_hit = FALSE;   /* self-modifying block guard: publish (`cur` 칸) */
    /* ★RF 는 «다음 한 명령» 만 산다 (SDM: 명령이 끝날 때마다 프로세서가 지운다 — IRET/POPF 가 세운
     *   것도 그 다음 명령이 끝나면 0).  블록 진입 때 RF 가 서 있으면 앞 블록의 IRET/POPF 가 세운
     *   것이고, 이 블록의 첫 명령이 그 «한 명령» 이다 — 코드 브레이크포인트 억제는 JIT 이 모델하지
     *   않으므로 진입에서 내려도 관측이 같다.  이 블록 자신의 IRET/POPF 가 세우는 것은 뒤에 남는다.
     *   (tcpu86i sweep: V86 32 비트 프레임의 IRETD 가 RF=1 을 실어 온 뒤 JIT 이 영영 안 지웠다.) */
    c->rflags &= ~(1ull << 16);
    /* ★직접 엣지 — 앞 블록이 엣지 i 로 나왔고 지금 이 블록이 그 목표다 → 링크 (첫 통과는 C, 둘째부터 직접).
     *   앞 블록이 그 사이 퇴거됐을 수 있다(이 조회가 그 슬롯을 썼을 수도) — 정체(tag·rip)로 확인한다. */
    if (g_jit_link_from) {
        jit_block_t *A = g_jit_link_from; g_jit_link_from = (jit_block_t *)0;
        if (g_jit_edge_on && g_jit_driver_now && A->valid && b->valid && A->code_len && A->tag == g_jit_link_tag && A->rip == g_jit_link_rip)
            jit_block_link_edge(A, g_jit_link_edge, b);
    }
    UINT32 raw;
    /* §x87-always — 블록은 «x87 이 얹혀 있다» 를 전제한다: 창이 열 때 들여왔고 (`jit_load_cpu`) 창 안에서는 늘 얹혀 있다. */
    { unsigned st_ = jit_segfb_stale(c); if (__builtin_expect(st_ != 0u, 0)) jit_segfb_stale_note(c, st_); }   /* §seg-bounds — 그물 */
    if (g_jit_driver_now) {
        /* ★드라이버가 히트 홉을 안에서 돌린다.  돌아오면 «나온 블록» 은 `cur`, 완주한 홉은 계수 둘. */
        jit_vcpu_t *jv = jit_vcpu_of(c);
        {   const UINT64 ers_ = jv->exit_rsp;          /* §exit-rsp — 재진입이면 바깥 실행의 값을 되돌린다 */
            raw = g_jit_driver(c, b);
            if (__builtin_expect(c->xmm_res, 0)) jit_xmm_spill_c(c, 5u);   /* §xmm-res — 드라이버도 C 로 돌아왔다 (`jit_call_block` 을 안 거친다) */
            jv->exit_rsp = ers_; }
        b = (jit_block_t *)jv->cur;                  /* 나온 블록 — 이후 장부는 전부 이것으로 */
        raw = jit_bail_k_fix(c, b, raw, TRUE);       /* §prc-k — proc 안 bail 의 k */
        g_jit_drv_entries++;
        if (g_jit_stats) {                           /* §link OUT 사유 census — 드라이버가 C 로 돌아온 «이유» (첫 해당 항목) */
            UINT32 d_ = JIT_RET_DONE(raw);
            /* 직선 끝·모드 더러움은 드라이버가 홉 안에서 처리한다 (rip 전진·모드 재계산) — 사유 1·3 은 이제 안 나온다 */
            UINT32 k_ = JIT_RET_KIND(raw);
            /* ★§link-now — 미링크 엣지(종류 EDGE0/1)는 드라이버가 홉으로 넘긴다: 사유가 아니다 (사유 1 은 이제 안 나온다).
             *   그 뒤 실제로 나온 이유(조회 미스 등)로 센다 — 이탈값에 엣지 종류가 남아 있어도. */
            int edge_ = (k_ == JIT_RET_KIND_EDGE0 || k_ == JIT_RET_KIND_EDGE1);
            int r_ = (d_ != b->ninsn)            ? 0     /* bail·side-exit */
                   : (k_ != 0u && !edge_)        ? 3     /* 그 밖의 종류 (RIPSET·STALE·JUMPED) */
                   : b->no_chain                 ? 2
                   : c->int_shadow               ? 4
                   : (c->rflags & RFLAGS_TF)     ? 5
                   : g_jit_exit               ? 6     /* 초인종 */
                   :                               7;    /* 조회 (limit·TLB·미스·스탬프) */
            g_jit_drv_out[r_]++;
            g_jit_drv_out_lookup = (r_ == 7);
            if (r_ == 7) { g_jit_drv_why = jit_drv_lookup_why(c); g_jit_drv_site = g_jit_drv_out_site; }   /* ★C 의 페치가 TLB 를 채우기 «전» */
        }
        dc_mode = b->mode;                           /* 체인 안에서 모드는 불변이지만 «나온 블록» 의 것을 쓴다 */
    } else {
        jit_vcpu_t *jv_ = jit_vcpu_of(c); const UINT64 ers_ = jv_->exit_rsp;   /* §exit-rsp — 재진입이면 바깥 실행의 값을 되돌린다 */
        raw = jit_call_block(b->fn, c);              /* §block-abi — 이탈값 (`JIT_RET_*`) */
        jv_->exit_rsp = ers_;
        raw = jit_bail_k_fix(c, b, raw, FALSE);      /* §prc-k */
    }
    if (g_pace_on) jit_pace_charge(c, b, raw, (BOOLEAN)!g_jit_driver_now);   /* §pacer — 드라이버는 홉마다 스스로 청구했다 */
    if (g_pace_on == 2u) jit_pace_wait(c);           /* §pacer — 앞섰으면 기다리고 한도를 다시 세운다 */
    else if (g_pace_on == 4u) jit_pace_wait_g(c);    /* §pacer 2 안 — 마감 발화 · 벽시계 동기 · 다음 마감까지 예산 */
    else if (g_pace_on == 3u) { c->cyc_left = 0x7FFFFFFF; c->cyc_mark = c->cyc_left; }   /* 검사만 — 낸 검사는 돌고 거의 안 나간다 (2^31 사이클마다 한 번) */
    const BOOLEAN straddle_fail = g_jit_straddle_fail;
    if (__builtin_expect(straddle_fail, 0)) {   /* §straddle-tail — 꼬리가 번역 때와 다르다: 이 블록을 버린다 (다음 조회가 다시 번역) */
        g_jit_straddle_fail = 0; jit_block_unlink(b); sg_retire(b); b->valid = 0;
    }
    UINT32 done = JIT_RET_DONE(raw), kind = JIT_RET_KIND(raw);
    BOOLEAN ripset = (kind == JIT_RET_KIND_RIPSET);   /* 장치가 rip 을 정했다 (INOUT 스텁) */
    if (kind == JIT_RET_KIND_MODE) { g_jit_side_exit = 1; g_jit_sp_undo.valid = 0; }   /* §flat-hop — 깨끗한 이른 끝 (rip · 모드 더러움은 블록이 썼다) */
    if (kind == JIT_RET_KIND_EDGE0 || kind == JIT_RET_KIND_EDGE1) {   /* 직접 엣지 — 다음 조회가 이 엣지를 링크한다 */
        g_jit_link_from = b; g_jit_link_tag = b->tag; g_jit_link_rip = b->rip; g_jit_link_edge = (UINT8)(kind - JIT_RET_KIND_EDGE0);
    }
    if (__builtin_expect(g_jit_link_audit, 0)) jit_link_audit(b);   /* JIT_LINK_AUDIT=1 — 나온 블록의 링크 부기를 검사 */
    if (kind == JIT_RET_KIND_JUMPED) g_jit_sp_undo.valid = 0;   /* 블록 안 되돌기 — 바일이 아니다: 앞 반복의 되돌림 기록이 done(=k+1)과 우연히 맞아도 안 되돌린다 */
    jit_sp_undo_settle(c, done, b->ninsn);           /* §sp-undo — k 에서 bail 했으면 SP 되돌림 */
    jit_vcpu_of(c)->cur = (const jit_block_t *)0;
#ifdef JIT_SPEEDTEST
    g_jit_cyc_native += tsc_rdtsc() - _nt;
#endif
    if (kind == JIT_RET_KIND_JUMPED) {               /* 블록 안 루프의 뒤로 팔이 초인종에 걸려 나갔다: rip = 목적지(블록이 썼다), 체인 계속 */
        g_jit_inblock_bell++;
        g_jit_blocks_run++;
        *chainable = TRUE; return STEP_OK;
    }
    if (kind == JIT_RET_KIND_STALE) {                /* 머리 자검이 어긋났다: 아무것도 안 돌았다(done 0), rip 그대로 → 재조회 */
        if (__builtin_expect(g_jit_bad_entry, 0)) {
            static char why_[160];
            snprintf(why_, sizeof why_, "블록 gpa=%08x rip=%08x mode=%02x 에 rip=%08x mode=%02x 로 들어왔다 ",
                     (unsigned)b->tag, (unsigned)b->rip, (unsigned)b->mode, (unsigned)(UINT32)c->rip, (unsigned)c->jit_mode);
            jit_strict_die("§link-audit 진입 자검", why_);
        }
        g_jit_edge_stale++;
        g_jit_blocks_run++;
        *chainable = TRUE; *done_out = 0;
        return STEP_OK;
    }
    BOOLEAN branch_end = (b->ends_branch && done == b->ninsn);
    if (b->mode_dirty && done == b->ninsn) c->jit_mode_dirty = 1u;   /* §flat-axis — 끝 명령의 세그먼트 적재가 돌았다 */
    if (ripset) c->jit_mode_dirty = 1u;             /* RIPSET — CS/모드가 바뀌었을 수 있다 (SMM 진입) */
    if ((!branch_end || b->soft_edge) && !ripset)   /* else terminator (or the device) set rip itself — §soft-edge 는 상수라 늘 옮긴다 */
        /* Self-modifying block guard: the bail came AFTER the store committed, so
         * resume at the instruction FOLLOWING it (cum[] has ninsn+1 entries). */
        jit_advance_rip(c, b, jit_block_cum(b)[(g_selfmod_hit && !g_jit_side_exit) ? done + 1 : done], dc_mode);   /* side-exit 은 제 done 을 든다 (REP 의 `again` 조기 종료 = 명령 미완 · I/O = k+1) — 지연 표식이 거기 얹혀도 +1 아님 */
    /* A helper raised a synchronous fault on instruction `done` (c->rip now points
     * at it).  Deliver it ourselves; on success resume at the handler (STEP_OK, no
     * VM redo).  If the mode's delivery isn't modelled, fall through to STEP_FALLBACK
     * and let the VM raise it (jit parity). */
    if ((g_pgflt_set || g_pmflt_set || g_jit_fault.active) && jit_deliver_pending(v, c)) {
        g_jit_blocks_run++;
        *chainable = FALSE; *done_out = done;
        return STEP_OK;
    }
    g_jit_blocks_run++;
    /* A no_chain terminator (IN/OUT, and the Group E IF/IDT/descriptor ops) ends the
     * block AND must hand back to the jit boundary so a device/PIC/IF change
     * re-evaluates pending IRQs.  Breaking the chain alone is not enough: the
     * dispatcher's post-block `continue` skips the §2.8 IRQ-delivery boundary, so a
     * newly-deliverable IRQ (an EOI-cascaded line, an IRQ unmasked by an STI/POPF that
     * raised IF over a pending line) would never be delivered while a tight JIT poll
     * loop spins — the actual hang seen in tcpuirq pile_order/isr_refire.  Ring the
     * universal doorbell so the next boundary services it (mirrors dbg_spark_poll). */
    if (branch_end && b->no_chain) g_jit_exit = 1;
    *chainable = branch_end && !b->no_chain;
    *done_out  = done;
    /* ★RIPSET — 장치가 rip 을 정했다: rip·CS 는 장치의 것, 블록은 그 명령 «뒤» 에서 깨끗이 끝났다 (done = k+1).
     *   side-exit 과 같은 부류(STEP_OK · 체인 안 함)이고, no_chain 처럼 초인종을 울려 경계가 새 상태를 다시 본다. */
    if (ripset) { g_jit_exit = 1; *chainable = FALSE; return STEP_OK; }
    /* Clean I/O side-exit: an IN/OUT committed (done==k+1), advanced RIP to the next
     * instruction, and rang g_jit_exit so the boundary services the pending event.
     * This is NOT a hypervisor fallback — RIP is already past the OUT — so classify it
     * as a clean (non-chainable) block-end (STEP_OK), exactly like a no_chain branch
     * terminator.  The dispatcher's STEP_OK `continue` then runs the boundary work and
     * re-enters the JIT, instead of bouncing the next op through the VM. */
    /* ★Self-modifying-store bail: the SAME shape as the I/O side-exit above — the store
     * committed and RIP was already advanced to the next instruction boundary
     * (cum[done+1]).  Reporting STEP_FALLBACK made the dispatcher read it as a coverage
     * gap and hand the guest to the VM ("the VM redoes it") on EVERY fire — an
     * jit→HV round-trip the un-guarded path never takes.  Measured 2026-08-06
     * (Win95 설치, 사용권 계약): every bail logged [jit-gap] and bounced through the
     * VM, and the guest died with a SUWIN UAE; classifying it as the clean,
     * non-chainable block end it actually is makes the same run pass. */
    if (g_selfmod_hit && done < b->ninsn) return STEP_OK;
    if (g_jit_side_exit && done < b->ninsn) return STEP_OK;
    /* ★§straddle-tail 실패도 같은 부류다 — 꼬리 검사는 걸친 명령 «앞» 에서 나갔고 rip 은 그 명령에 서 있다 (앞 명령들은
     *   커밋).  커버리지 bail 이 아니라 «이 블록이 낡았다» 이므로 깨끗한 끝으로 돌려보낸다: 다음 조회가 그 rip 을 다시 번역하고,
     *   꼬리 페이지가 내려갔으면 번역이 JEND_STRADDLE 로 끝나 위의 §fetch-pf 가 #PF 를 JIT 안에서 낸다.  전에는 jit_classify 가
     *   STEP_FALLBACK 으로 읽어 HV 로 넘겼다 — 실측 2026-10-27 Win98 설치(install-kor-reboot3, 실 Award · A20 때문에 HV 를 믿을
     *   수 없는 축)에서 KERNEL32 의 걸친 jz/call/push/inc/lea 가 `[jit-gap]` 으로 줄줄이 HV 에 갔다 (Win98 은 코드 페이지를
     *   버렸다 다시 올린다). */
    if (straddle_fail && done < b->ninsn) return STEP_OK;
    return jit_classify(b, done);
}

/* Cap=1 single-step on the JIT.  Runs EXACTLY one
 * guest instruction natively, advances RIP to its end, and returns the committed
 * count (1 on success; 0 on a coverage miss OR a memory bail on the instruction —
 * the caller then steps it via jit/VM, which delivers any fault).  Used for the
 * single-step regimes (STI/MOV-SS shadow with a pending IRQ; TF) where the IRQ /
 * #DB delivery decision must be evaluated at the boundary EXACTLY after this one
 * instruction — a multi-insn jit_run_block would run past it and mis-decide (the
 * sti_shadow architectural landing).  The caller ALWAYS returns to the dispatcher
 * boundary afterward, which runs the §2.8 shadow-expire + IRQ/#DB delivery, so no
 * chain bookkeeping / doorbell is needed here.
 *
 * cap=1 CACHE (g_jit_step_cache): mirrors jit_run_one's g_jit_cache SMC
 * validation, but for single-instruction blocks kept SEPARATE from the chain
 * cache (a cap=1 block differs from the uncapped block at the same RIP).  This
 * path is NOT rare — the STI/MOV-SS shadow single-steps its protected
 * instruction on EVERY pass (e.g. PoP's switcher mov-sp before 0x524), and TF
 * regions re-step the same RIPs.  Re-translating each call made that ONE
 * instruction disproportionately slow, and since an IRQ is delivered at the
 * boundary of the block PRECEDING it, that inflated dwell funneled HW IRQs onto
 * the shadow-boundary (the PoP variant-W hazard window).  Caching drops it to a
 * normal cached-block run; delivery still lands at the exact next boundary
 * (faithful — the shadow bars only the boundary BEFORE the protected insn, not
 * after it).  (g_jit_step_cache is declared up by g_jit_cache so jit_flush_all
 * can drop it on gen-wrap.) */
step_res_t jit_step_one(vcpu_t *v, jit_cpu_t *c, BOOLEAN tf_armed, UINT32 *done_out)
{
    *done_out = 0;
    g_jit_vcpu = v;
    vm_seg_t cs   = c->seg[VM_SEG_CS];
    BOOLEAN  is32 = vm_seg_is_32bit(cs);
    UINT64   dc_off = is32 ? (c->rip & 0xFFFFFFFFu) : (c->rip & 0xFFFFu);
    UINT32   dc_lin = (UINT32)(cs.base + dc_off);
    UINT32   dc_gpa = dc_lin;
    if (c->cr0 & (1ull << 31)) (void)xlate(c, dc_lin, 1, &dc_gpa);
    jit_mode_refresh(c);                                  /* §mode-word — 단일 스텝은 매번 경계다 */
    UINT8    dc_mode = c->jit_mode;

    /* cap=1 cache lookup — mirrors jit_run_one's g_jit_cache validation (gen +
     * tag + mode + per-line SMC stamps).  A hit reuses the compiled 1-insn block
     * (no re-translate); a miss evicts + translates (force_step1) + records
     * stamps/codebits, exactly like the chain cache. */
    jit_block_t *b = &g_jit_step_cache[JIT_KEY_HASH(dc_gpa, dc_mode, (UINT32)dc_off) & JIT_STEP_CACHE_MASK];   /* 칸 해시 = 키 셋 (JIT_SET_IDX 와 같은 식) */
    BOOLEAN hit = b->valid && b->gen == g_dc_gen &&
                  b->tag == dc_gpa && b->mode == dc_mode && b->rip == (UINT32)dc_off;   /* 진입 rip 도 키 (DESIGN-CHAIN §2-b) */
    if (!hit) {
        sg_retire(b);                                 /* §smc-guard */
        b->valid = 0;
        if (b->code_len) { jit_block_unlink(b); jit_code_free((UINT8 *)(void *)b->fn, b->code_cls); jit_wsite_free(b); b->code_len = 0; }   /* 엣지 되돌리기 먼저 */
        UINT16 ninsn; UINT32 nbytes;
        g_jit_force_step1 = TRUE;
        UINT8 xend; UINT32 fetch_bad = 0;       /* 단일 스텝은 디스패처 프롤로그 뒤에서만 불린다 — 페치 폴트는 거기서 났다 */
        jit_fn fn = jit_translate(v, c, b, dc_gpa, dc_mode, is32, &ninsn, &nbytes, &xend, &fetch_bad);
        g_jit_force_step1 = FALSE;
        if (!fn) return STEP_FALLBACK;               /* uncovered → caller drops to the VM */
        UINT32 line0   = dc_gpa >> DC_LINE_SHIFT;
        UINT32 line_hi = (dc_gpa + nbytes - 1) >> DC_LINE_SHIFT;
        UINT32 nl      = line_hi - line0 + 1;
        if (nl > JIT_MAX_LINES) { nl = JIT_MAX_LINES; g_jit_line_clamp++; }   /* §line-clamp */
        b->tag = dc_gpa; b->mode = dc_mode; b->gen = g_dc_gen; b->fn = fn;
        if (g_jprof_on) (void)jprof_slot(dc_gpa, dc_mode, ninsn);   /* JIT_PROF — 칸의 명령 수 */
        b->ninsn = ninsn; b->nbytes = nbytes; b->rip = (UINT32)dc_off; b->nlines = (UINT8)nl;   /* 진입 rip — 블록 키의 항 */
        b->straddle = g_xlate_straddle; b->tail_pg = g_xlate_tail_pg;   /* §straddle-tail */
        b->valid = 1;
        if (g_sg_on) sg_register(b);                  /* §smc-guard */
        if (!sg_block_cacheable(b)) { sg_kill_block(b); g_sg_oneshot++; }   /* 보호 못 함 — 이번 한 번만 돈다 */
    }
    cpw_note_exec(b);                                 /* §page-exec */

    /* TF single-step only: surface the executed mnemonic for the run loop's #DB
     * gate (insn_vectored — INT/INT3/INTO clear TF + vector through a gate, so they
     * leave no trailing single-step #DB).  The cap=1 leg (jit_step_one) must set
     * g_last_mnemonic, else a stale value mis-decides the #DB (the
     * SR V86 div-anchor spurious-#DB-on-the-INT-frame class).  Decoded fresh at c's
     * RIP (not yet advanced).  Skipped when !tf_armed (shadow-only path):
     * the #DB gate short-circuits on tf_armed, so g_last_mnemonic is unread there. */
    if (tf_armed) {
        UINT8 ib[15]; idec_t md;
        fetch15(v, c, ib);
        g_last_mnemonic = jit_decode(ib, dc_mode, &md) ? md.mnemonic
                                                            : ZYDIS_MNEMONIC_INVALID;
    }

    g_jit_fault.active = 0;
    g_jit_side_exit = 0;                             /* cleared; `again`/I/O side-exit sets it */
    jit_vcpu_of(c)->cur = b; g_selfmod_hit = FALSE;   /* self-modifying block guard: publish (`cur` 칸) */
    /* ★RF 는 «다음 한 명령» 만 산다 (SDM: 명령이 끝날 때마다 프로세서가 지운다 — IRET/POPF 가 세운
     *   것도 그 다음 명령이 끝나면 0).  블록 진입 때 RF 가 서 있으면 앞 블록의 IRET/POPF 가 세운
     *   것이고, 이 블록의 첫 명령이 그 «한 명령» 이다 — 코드 브레이크포인트 억제는 JIT 이 모델하지
     *   않으므로 진입에서 내려도 관측이 같다.  이 블록 자신의 IRET/POPF 가 세우는 것은 뒤에 남는다.
     *   (tcpu86i sweep: V86 32 비트 프레임의 IRETD 가 RF=1 을 실어 온 뒤 JIT 이 영영 안 지웠다.) */
    c->rflags &= ~(1ull << 16);
    { unsigned st_ = jit_segfb_stale(c); if (__builtin_expect(st_ != 0u, 0)) jit_segfb_stale_note(c, st_); }   /* §seg-bounds — 그물 */
    UINT32 raw;
    {   jit_vcpu_t *jv_ = jit_vcpu_of(c); const UINT64 ers_ = jv_->exit_rsp;   /* §exit-rsp */
        raw = jit_call_block(b->fn, c);              /* §block-abi — 이탈값 (`JIT_RET_*`) */
        jv_->exit_rsp = ers_;
        raw = jit_bail_k_fix(c, b, raw, FALSE); }    /* §prc-k */
    if (__builtin_expect(g_jit_straddle_fail, 0)) { g_jit_straddle_fail = 0; sg_retire(b); b->valid = 0; }   /* §straddle-tail */
    UINT32 done = JIT_RET_DONE(raw);
    BOOLEAN ripset = (JIT_RET_KIND(raw) == JIT_RET_KIND_RIPSET);   /* 장치가 rip 을 정했다 (INOUT 스텁) */
    if (JIT_RET_KIND(raw) == JIT_RET_KIND_MODE) { g_jit_side_exit = 1; g_jit_sp_undo.valid = 0; }   /* §flat-hop — 깨끗한 이른 끝 */
    jit_sp_undo_settle(c, done, b->ninsn);           /* §sp-undo — k 에서 bail 했으면 SP 되돌림 */
    jit_vcpu_of(c)->cur = (const jit_block_t *)0;
    BOOLEAN branch_end = (b->ends_branch && done == b->ninsn);
    if (ripset) c->jit_mode_dirty = 1u;             /* RIPSET — CS/모드가 바뀌었을 수 있다 */
    if ((!branch_end || b->soft_edge) && !ripset)   /* else terminator (or the device) set rip itself — §soft-edge 는 상수라 늘 옮긴다 */
        /* Self-modifying block guard: the bail came AFTER the store committed, so
         * resume at the instruction FOLLOWING it (cum[] has ninsn+1 entries). */
        jit_advance_rip(c, b, jit_block_cum(b)[(g_selfmod_hit && !g_jit_side_exit) ? done + 1 : done], dc_mode);   /* side-exit 은 제 done 을 든다 (REP 의 `again` 조기 종료 = 명령 미완 · I/O = k+1) — 지연 표식이 거기 얹혀도 +1 아님 */
    g_jit_blocks_run++;
    *done_out = done;
    if ((g_pgflt_set || g_pmflt_set || g_jit_fault.active)
        && jit_deliver_pending(v, c)) return STEP_OK;                   /* fault delivered */
    /* Same as jit_run_one: an SMC bail is a clean block end, not a coverage gap. */
    if (g_selfmod_hit && done < b->ninsn) return STEP_OK;
    if (ripset) { g_jit_exit = 1; return STEP_OK; }               /* RIPSET — 장치가 rip 을 정했다 (jit_run_one 과 같다) */
    /* ★Same as jit_run_one: a clean side-exit (DSL `again` — a REP «런» that did one
     * element under TF and comes back to the same rip) is a clean end, not a miss.
     * rip stays on the REP (done == 0) and the boundary delivers the #DB — exactly
     * the silicon's per-iteration single-step trap. */
    if (g_jit_side_exit && done < b->ninsn) return STEP_OK;
    return jit_classify(b, done);
}

/* Run a chain of native blocks.  Successive branch-terminated blocks
 * execute back-to-back without returning to the jit dispatcher — skipping its
 * per-iteration prologue (fetch-#PF xlate, speed/meas/diff probes) on each chained
 * edge.  Because the dispatcher's bottom-of-loop boundary work is skipped while
 * chaining, a matured spark / host preempt raises the universal g_jit_exit
 * request and jit_service_exit_request() does the async part (host-event poll,
 * §2.5 pending-IRQ delivery) — without it a tight fully-translated loop (e.g.
 * `dec cx; jnz`) would starve the guest's timer IRQ.
 * The chain breaks back to the dispatcher when a block ends at a non-branch (the
 * JIT steps that op), the universal g_jit_exit request trips (a host
 * preempt, a matured virtual-IRQ spark, or any other "stop the jit flow"
 * source — the VM_EXIT analog, then reason-dispatched), or the JIT_CHAIN_MAX
 * backstop fires.  Writes total insns run to *ninsn_out (0 ⇒ nothing translatable
 * at the entry RIP) and returns the last block's step_res_t (STEP_OK when it broke
 * on a chainable boundary; STEP_FALLBACK when the last block ended on a mem/coverage
 * bail — the dispatcher then drops to the VM). */


/* ★찬 경로를 **따로** 둔다.  본문을 `jit_run_block` 안에 두면 그 함수가 64 바이트
 * 늘었다 (실측: 0x21b4 → 0x21f4).  이 리포가 이 함수의 코드 배치에 유별나게
 * 민감한 자리라(아래 「호출 지점은 하나여야 한다」 = +6.3%) 뜨거운 길에는
 * `cmp`+`jne` 만 남긴다. */
static __attribute__((noinline, cold)) void
jit_vcpu_invariant_broke(const jit_cpu_t *c)
{
    static BOOLEAN said_;
    if (said_) return;
    said_ = TRUE;
    serial_printf("[jit] ★★jit_vcpu 불변량 위반 — 블록의 c=%lx 인데 활성은 %lx 다."
                  "  DSL 지역 값이 남의 스택을 쓴다\n",
                  (UINT64)(UINTN)c, (UINT64)(UINTN)g_jit_active_c);
}

step_res_t jit_run_block(vcpu_t *v, jit_cpu_t *c, BOOLEAN *irq_armed,
                         BOOLEAN intr_win, UINTN *ninsn_out)
{
    /* ★★불변량 — 블록이 도는 `c` 는 «`jit_vcpu_t` 안에 박힌 것» 이어야 한다
     *   (`jit_engine.h` §jit_vcpu_t).  아니면 DSL 지역 값이 짚는 음수 변위
     *   (`JIT_LET_DISP`)가 남의 스택 128 바이트를 쓴다 — 조용하고 치명적인
     *   부류라 «한 번» 이라도 눈에 보이게 만든다.  `jit_run` 이 그 지역의
     *   주소를 공표하므로(`g_jit_active_c`) 동일성 비교면 족하다.
     * ★루프 «밖» 이다 — 안에 넣으면 `jit_run_one` 호출 지점이 늘어난 것과 같은
     *   부류로 핫 루프를 건드린다 (아래 «호출 지점은 하나» 주석). */
    if (__builtin_expect(c != g_jit_active_c, 0))
        jit_vcpu_invariant_broke(c);
    /* §res-slow-stub — 자리의 `call [rbp+d]` 가 짚는 표가 채워져 있나 (`jit_vcpu_bind_stubs`).  안 채워졌으면
     *   첫 느린 길이 NULL 을 부른다 — 조용한 세그폴트 부류라 여기서 이름 붙여 죽는다.  루프 밖, 비교 하나. */
    if (__builtin_expect(((jit_vcpu_t *)((UINT8 *)c - offsetof(jit_vcpu_t, cpu)))->slow_stub[0] != g_jit_slow_stub[0], 0))
        jit_strict_die("§res-slow-stub", "vcpu 의 스텁 표가 안 묶였다 (jit_vcpu_bind_stubs)");
    /* ★§block-abi-check — 「블록 진입 RSP ≡ 8 (mod 16)」 의 전제 = 이 프레임의 RSP 가
     *   16 정렬이다.  프레임은 고정(alloca 없음)이라 여기와 아래 루프의 `call` 자리가
     *   같은 RSP 다.  프로세스당 1 회만 본다 — 깨지면 조용한 크래시 부류라 크게 찍는다. */
    {   static BOOLEAN abi_checked;
        if (__builtin_expect(!abi_checked, 0)) {
            UINTN sp; __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
            abi_checked = TRUE;
            if (sp & 15u)
                serial_printf("[jit] ★§block-abi: 체인 프레임 RSP=%x 가 16 정렬이 아니다 — 블록의 C 호출이 ABI 를 깬다\n", (UINT64)sp);
        }
    }
    UINTN      total = 0;
    step_res_t res   = STEP_OK;          /* last block's step_res (returned) */
    c->jit_mode_dirty = 1u;              /* §mode-word — 경계다: 디스패처가 그 사이 무엇을 했든 다시 센다 */
    g_jit_driver_now = jit_driver_now(); /* 이번 체인의 축 (드라이버 / C 트램펄린) */
    /* ★축이 «바뀌면» 블록 캐시를 통째로 비운다.  링크된 엣지는 블록 안의 `jmp` 라 드라이버가 꺼져도(markverify
     *   무장 · bisect 예산 · jprof) 그대로 뛰는데, C 트램펄린 축은 «나온 블록» 을 `cur` 로 안 읽어 A 의 장부에 B 의 이탈값이
     *   앉는다 (실측 2026-09-19: tcpuirqp SWEEP 이 `cmp ax,sp ; jnb` 블록에서 done 1 < 2 → «갭» 으로 얼었다 — 링크된 뒤
     *   블록의 done 이었다).  비우면 새 축의 블록이 새로 번역된다 (markverify 는 cap=1 · 엣지 없음).  드문 사건이라 O(n) 무효화면 족하다. */
    {   static BOOLEAN axis_prev_, axis_init_;
        if (!axis_init_) { axis_init_ = TRUE; axis_prev_ = g_jit_driver_now; }
        else if (axis_prev_ != g_jit_driver_now) {
            axis_prev_ = g_jit_driver_now; jit_flush_all();
            serial_printf("[jit] §link: 축이 바뀌었다 (드라이버 %a) — 블록 캐시를 비웠다 (링크된 엣지가 C 축으로 새지 않게)\n",
                          g_jit_driver_now ? "ON" : "OFF");
        }
    }
    g_jit_link_from  = (jit_block_t *)0; /* 경계를 지났으면 «엣지로 나온 앞 블록» 은 무효 (그 사이 IRQ 가 배달됐을 수 있다) */
    sg_slowpg_decay();                   /* §smc-blkcap · §win0 selfkill — 식은 페이지의 느린 모양 블록을 버린다 (세대마다 한 번) */
    wsd_sweep();                         /* §wsite-decay — 2 s 동안 조건을 안 밟은 자리 패치를 되돌린다 (세대마다 표의 1/20) */
    stub2_decay(WSD_EPOCHS); /* §stub2 — 바꿔 낀 스텁 자리를 2 s 마다 창 스텁으로 */
    for (UINT32 chainlen = 0; ; chainlen++) {
        BOOLEAN chainable;
        UINT32  done;
        /* ★호출 지점은 «하나» 여야 한다 — 둘이면 컴파일러가 jit_run_one 인라인을
         * 포기한다 (실측 +6.3% 실행 명령, 2026-08-29). */
        res    = jit_run_one(v, c, &done, &chainable);
        total += done;
        /* markverify (sweep/diff): return after ONE block so the dispatcher sees
         * a region marker at the instruction boundary (cap=1 makes each instruction its own
         * block) and ends the window on it (JIT_EXIT_MARKER).  But still mature sparks and
         * deliver a pending IRQ BEFORE returning — the chain-loop delivery below is
         * skipped by the early return, and an IRQ scenario (tcpuirq) raises an IRQ
         * then spins in a wait loop until its ISR runs; without delivery here that
         * loop never advances (each cap=1 block re-runs the poll, IRQ never lands). */
        if (jit_in_markverify()) {
            if (g_jit_exit) jit_service_exit_request(v, c, irq_armed, intr_win, TRUE);
            break;
        }
        if (!chainable) break;                      /* untranslatable / straight-end / mem-bail / verify */
        /* §xcount (2026-09-21) — 이분 예산은 체인 루프를 «안» 끊는다: 명령마다의 브릿지가 정확한
         *   경계에서 side-exit 하고 run.c 가 HV 로 넘긴다.  (옛 «블록 하나마다 서비스» 와 NOCHAIN 변종은 갔다.) */
        if (chainlen + 1u >= JIT_CHAIN_MAX) break;  /* liveness backstop */
        if (c->rflags & RFLAGS_TF) break;                     /* TF → 1 명령 경로.  ★그림자는 끊지 않는다 (§shadow-entry — 다음 조회가 표시를 본다) */
        /* (지연 스파크는 폴링하지 않는다 — 만기는 휠의 엣지 → PIC → bsp_kick → 이 초인종.  홉이 C 로
         *  안 돌아오는 드라이버 체인에서도 같은 길이다.) */
        if (g_jit_exit) {                        /* universal "break jit flow" request */
            jit_service_exit_request(v, c, irq_armed, intr_win, TRUE);  /* chain delivers IRQ itself */
            break;                                  /* re-evaluate fresh in the dispatcher */
        }
    }
    *ninsn_out = total;
    return res;          /* a chainable break leaves res == STEP_OK (full commit);
                         * a !chainable break carries the last block's HALT/FALLBACK */
}


/* Public JIT control (declared in jit_engine.h). */
BOOLEAN jit_is_on(void)          { return g_jit_on; }

#if DEBUG_MODE >= 1 && DEBUG_FREEZE
/* Push the LIVE jit register file into the canonical backend state so a
 * freeze/snapshot dump captures the jit's ACTUAL position (e.g. a wedge at
 * 0:13) instead of the stale last-VM-handoff regs that kvm_save_hw_state would
 * otherwise read.  No-op when no jit window is active (g_jit_active_c
 * NULL → jit_snapshot_sync_out returns immediately).  Safe to call from the
 * off-BSP watchdog while the BSP is wedged inside the jit: a wedged jit
 * is not mutating its own register file, and the same off-thread KVM ioctls the
 * snapshot already issues succeed here too. */
void jit_sync_live_for_dump(void)
{
    if (g_jit_vcpu) jit_snapshot_sync_out(g_jit_vcpu);
}
#endif /* DEBUG_FREEZE */
