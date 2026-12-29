/*
 * guest/cpu/x86/markverify.c — the differential-verification oracle.  ★엔진 밖, vcpu 층의 도구다: 엔진(JIT·HV)은
 * 영역 마커(E6 E9 · 8A00 VERIFY_START/END)를 지나면 창을 끝내 «알리기만» 하고 (JIT = `JIT_EXIT_MARKER`,
 * HV = 그 IOIO exit), vcpu_run 이 `markverify_marker` 를 부른다.  여기서 두 엔진을 번갈아 돌린다:
 *   START — 기준(hw_state + GPR + 희소 RAM)을 뜬다.
 *   END   — 라이브 레그의 결과를 모으고, 기준으로 되돌려 SOURCE·TARGET 레그를 각자의 엔진으로 다시 돌린 뒤
 *           두 전체 스냅샷(RAM+장치)을 바이트 대조한다 (snapshot_mem_equal, zero-tolerance).
 * 레그는 백엔드 창(cpu_backend.h)을 통해 돈다 — 엔진 안으로 들어가 중첩 실행하지 않는다.  상태는 창 경계에서
 * 늘 HW 백엔드(v->ops)에 있으므로 엔진 내부 상태(JIT 레지스터 파일)를 건드리지 않는다.
 * The marker port (0xE9) and the public API (jit_set_markverify / jit_verify_marker / jit_try_e9_marker /
 * jit_mv_hv_marker_hit / ...) are the contract the testcpu COMs and the guest debug port rely on.
 */
#include "guest/cpu/x86/jit/jit_engine.h"
#include "guest/cpu/x86/jit/jit_internal.h"  /* shared decode vocab + de-static'd cross-file handles */
#include "guest/command.h"
#include "guest/cpu/x86/vm/vcpu.h"      /* vcpu_handle_exit — canonical VMEXIT dispatcher (mv_hv_replay) */
#include "guest/cpu/x86/cpu_backend.h"  /* g_jit_backend — JIT 레그의 창 */
#include "guest/cpu/x86/markverify.h"
#include "guest/cpuid/cpuid.h"
#include "guest/ioport.h"
#include "guest/mmio.h"
#include "fs/meta.h"            /* meta_log_flush — bare-metal jit post-mortem */
#include "tools/debug/config.h" /* DEBUG_META_LOG */
#include "guest/pic/pic.h"
#include "guest/smm.h"        /* smm_rsm — software SMM exit under jit (ih_rsm) */
#include "ui/ui.h"           /* ui_is_guest_paused — §2.8 boundary pause poll */
#include "vm.h"              /* vm_reset_pending — in-jit HLT housekeeping */
#include "host/event.h"      /* host_poll_events / host_wait_for_event — pivot host-event drain */
#include "tools/serial.h"
#include "tools/pmm.h"
#include "tools/tsc.h"
#include "tools/debug/checkpoint.h"   /* checkpoint_break — TEST-mode gap halt */
#include "tools/debug/breakpoint.h"   /* bp_set/bp_clear — sweep fault-delivery stop */
#include "tools/debug/codepatch_bp.h" /* cpbp_* — TF/DR-free single-step for the snapshot differ */
#include "tools/snapshot.h"           /* snapshot_save_mem / snapshot_mem_equal — diff comparator */
#include "cpu.h"
#include <Zydis/Zydis.h>
#include "guest/cpu/x86/jit/jit_emit.h"  /* bounded x86-64 encoder for the JIT */
#include <stdlib.h>
#include <stddef.h>          /* offsetof — JIT register-file displacements */
/* Marker-bounded verify mode (TEST_ENGINE sweep): guest runs under pure jit (no
 * per-instruction diff — the scaffolding is never compared); the VERIFY_START/END
 * markers around the codebuf trigger a once-per-case full-state engine-vs-engine
 * comparison.  markverify_marker (defined after the oracle helpers it reuses) acts on the
 * marker; vcpu_run calls it when an engine window ends on one. */
extern volatile int g_verify_marker;   /* 0 none / 1 START / 2 END (defined with the marker handler) */
UINT8 g_markverify = 0;
/* 0xE9 immediate-OUT markers (E6 E9) carry no START/END value — AL is test data — so
 * the region TOGGLES: the first marker opens (START), the next closes (END).
 * g_mv_replaying is set while a replay leg (either engine) runs from the baseline; the only
 * 0xE9 the replay reaches is that region's END marker (it holds no debug output or cpbp), so
 * both engines' handlers treat any 0xE9 there as END (no toggle). */
static BOOLEAN          g_e9_region    = FALSE;
static volatile BOOLEAN g_mv_replaying = FALSE;
static UINT32 mv_ncase, mv_nmis;       /* tally (defined here for the off-summary) */
void  jit_set_markverify(UINT8 on)
{
    if (!on && g_markverify)            /* off: emit the tally — a silent 0-case run
                                         * must be distinguishable from a clean pass */
        serial_printf("[markverify] off: %d cases compared, %d mismatch\n",
                      (UINT64)mv_ncase, (UINT64)mv_nmis);
    if (on) { mv_ncase = 0; mv_nmis = 0; }
    g_markverify = on; g_verify_marker = 0; g_e9_region = FALSE;
    jit_no_undef_refresh();
}
UINT8 jit_in_markverify(void)       { return g_markverify; }

static UINT8 diff_base[1024];

/* Full-snapshot compare buffers for markverify (markverify_marker): two RAM snapshots (jit
 * post-state, native post-state) byte-compared by snapshot_mem_equal — the
 * zero-tolerance diff comparator (project_codepatch_bp_diff_methodology pillar 2).
 * Allocated lazily, ~2 MB each (RLE'd divanchor ~0.9 MB). */
#define DIFF_SNAP_CAP   (2u * 1024u * 1024u)
static UINT8 *g_diff_snap_si, *g_diff_snap_sn;
static BOOLEAN diff_snap_init(void)
{
    if (!g_diff_snap_si) g_diff_snap_si = (UINT8 *)(UINTN)pmm_alloc_pages(DIFF_SNAP_CAP / 4096u);
    if (!g_diff_snap_sn) g_diff_snap_sn = (UINT8 *)(UINTN)pmm_alloc_pages(DIFF_SNAP_CAP / 4096u);
    return g_diff_snap_si && g_diff_snap_sn;
}


/* ================================================================== *
 * Full-state differential memory oracle (sparse RAM baseline)         *
 *                                                                      *
 * The scaled-down diff captures only ONE ≤4-byte operand, so it cannot *
 * verify the memory effects of multi-region instructions (INT n /      *
 * IRETD / far CALL·RET frames + IDT/GDT reads, string ops).  This      *
 * verifies them COMPLETELY: snapshot ALL guest RAM as a baseline, run  *
 * jit, record its dirtied pages, restore, run native, record its    *
 * dirtied pages, compare.  Any divergent write ANYWHERE (incl. to a    *
 * previously-zero page) is caught — no assumption about touched region.*
 *                                                                      *
 * Memory-feasible despite a 128 MB guest: store only NON-ZERO pages    *
 * (most guest RAM is zero, exactly why snapshots compress to a few MB).*
 * If the non-zero set or an instruction's dirty set exceeds capacity   *
 * (e.g. a 20 MB DOS/4GW image, or a huge REP), capture fails and the   *
 * caller falls back to the single-region path.  Only NON-trusted       *
 * (complex) instructions reach the diff, so the O(RAM) cost is rare.   */

#define ORACLE_BASE_CAP   2048   /* sparse baseline: max non-zero pages (~8 MB) */
#define ORACLE_DIRTY_CAP  64     /* max pages one instruction may dirty         */

static UINT8 **g_ob_ptr  = NULL;  /* [guest page] -> baseline 4K copy, or NULL (page was zero) */
static UINT8  *g_ob_pool = NULL;  /* ORACLE_BASE_CAP × 4096 backing slots       */
static UINT32  g_ob_np   = 0;     /* total guest RAM pages                       */
static BOOLEAN g_ob_tried = FALSE;

typedef struct {
    UINT32  page[ORACLE_DIRTY_CAP];
    UINT8   buf [ORACLE_DIRTY_CAP][GUEST_PAGE_SIZE];
    UINT32  n;
    BOOLEAN overflow;
} oracle_dirty_t;
static oracle_dirty_t g_od_i;   /* jit dirtied-page set (markverify baseline rollback) */

static BOOLEAN oracle_mem_init(void)
{
    if (g_ob_tried) return g_ob_ptr != NULL;
    g_ob_tried = TRUE;
    g_ob_np = (UINT32)(g_guest_ram_size >> GUEST_PAGE_SHIFT);
    UINTN  ptr_pages = (UINTN)(((UINT64)g_ob_np * sizeof(UINT8 *) + 4095) / 4096);
    UINT64 ptr_pa  = pmm_alloc_pages(ptr_pages);
    UINT64 pool_pa = pmm_alloc_pages(ORACLE_BASE_CAP);
    if (!ptr_pa || !pool_pa) {
        serial_printf("[oracle] baseline alloc failed (np=%d) — single-region fallback\n",
                      (UINT64)g_ob_np);
        return FALSE;
    }
    g_ob_ptr  = (UINT8 **)(UINTN)ptr_pa;
    g_ob_pool = (UINT8  *)(UINTN)pool_pa;
    return TRUE;
}

static BOOLEAN page_all_zero(const UINT8 *p)
{
    const UINT64 *q = (const UINT64 *)p;
    for (UINTN i = 0; i < GUEST_PAGE_SIZE / 8; i++) if (q[i]) return FALSE;
    return TRUE;
}
static BOOLEAN page_eq(const UINT8 *a, const UINT8 *b)
{
    const UINT64 *x=(const UINT64*)a, *y=(const UINT64*)b;
    for (UINTN i = 0; i < GUEST_PAGE_SIZE / 8; i++) if (x[i]!=y[i]) return FALSE;
    return TRUE;
}

/* Snapshot all non-zero guest pages into the sparse baseline.  FALSE on
 * capacity overflow (caller falls back to the single-region path). */
static BOOLEAN oracle_capture_base(void)
{
    UINT32 used = 0;
    for (UINT32 p = 0; p < g_ob_np; p++) {
        UINT8 *gp = guest_pages[p];
        if (page_all_zero(gp)) { g_ob_ptr[p] = NULL; continue; }
        if (used >= ORACLE_BASE_CAP) return FALSE;
        UINT8 *slot = g_ob_pool + (UINTN)used * GUEST_PAGE_SIZE;
        for (UINTN i = 0; i < GUEST_PAGE_SIZE; i++) slot[i] = gp[i];
        g_ob_ptr[p] = slot;
        used++;
    }
    return TRUE;
}

/* Record every guest page that now differs from the baseline into `d`. */
static void oracle_collect_dirty(oracle_dirty_t *d)
{
    d->n = 0; d->overflow = FALSE;
    for (UINT32 p = 0; p < g_ob_np; p++) {
        UINT8 *gp = guest_pages[p];
        const UINT8 *base = g_ob_ptr[p];
        BOOLEAN dirty = base ? !page_eq(gp, base) : !page_all_zero(gp);
        if (!dirty) continue;
        if (d->n >= ORACLE_DIRTY_CAP) { d->overflow = TRUE; return; }
        d->page[d->n] = p;
        for (UINTN i = 0; i < GUEST_PAGE_SIZE; i++) d->buf[d->n][i] = gp[i];
        d->n++;
    }
}

/* Undo a side's writes: restore the pages it dirtied back to the baseline. */
static void oracle_restore(const oracle_dirty_t *d)
{
    for (UINT32 k = 0; k < d->n; k++) {
        UINT8 *gp = guest_pages[d->page[k]];
        const UINT8 *base = g_ob_ptr[d->page[k]];
        if (base) for (UINTN i=0;i<GUEST_PAGE_SIZE;i++) gp[i]=base[i];
        else      for (UINTN i=0;i<GUEST_PAGE_SIZE;i++) gp[i]=0;
        dc_note_write((UINT32)(d->page[k] << GUEST_PAGE_SHIFT), GUEST_PAGE_SIZE);   /* ★되돌림도 쓰기다 — §smc-guard 장부 */
    }
}



/* ================================================================== *
 * Marker-bounded verify (TESTCPU sweep).  The COM brackets the instruction-under-
 * test codebuf with VERIFY_START/END; the guest runs under pure jit (no per-
 * instruction diff), and at the markers we compare the WHOLE region once: take a
 * full RAM+device snapshot at END (jit result), restore to the START baseline,
 * HV-replay the region, snapshot again (HV result), then snapshot_mem_equal.
 *
 * ZERO-TOLERANCE: every difference is reported.  No DR6/DR7/MXCSR/segment-G / undef-
 * RFLAGS / dead-stack carve-outs — snapshot_mem_equal masks only the volatile
 * snapshot-header metadata (timestamp/wall-time), nothing in guest state.  Any
 * undefined-flag or representation divergence is a real finding to drive a fix
 * (test-mode bit-parity), not something to mask away.
 * ================================================================== */
extern volatile int g_verify_marker;          /* 0 none / 1 START / 2 END (jit_verify_marker) */
static BOOLEAN      mv_in_region = FALSE;
static guest_gprs_t mv_base_g;

/* Verify-sweep engine selection (TEST_ENGINE=sweep,test=…,ref=… → vmm_test.c 가 src/dst 로).  The sweep compares two
 * runs of the marker-bounded region — a SOURCE leg (produces g_diff_snap_si) and a
 * TARGET leg (produces g_diff_snap_sn) — and each leg's engine is independently
 * chosen, which ISOLATES a mismatch:
 *   HV↔HV / JIT↔JIT (same engine both legs) diverging ⇒ the SNAPSHOT round-trip is the
 *     culprit (or the engine is non-deterministic), NOT an engine difference;
 *   JIT↔HV clean-in-hh-but-flaky ⇒ a real JIT-vs-HV engine difference.
 * Engines: LIVE = the live run-loop jit/JIT execution (SOURCE only); HV =
 * mv_hv_replay (vmrun from the baseline); JIT = mv_jit_leg (JIT windows
 * run from the baseline).  Default: SOURCE=LIVE, TARGET=HV (legacy sweep). */
enum { MV_ENG_LIVE = 0, MV_ENG_HV = 1, MV_ENG_JIT = 2 };
int g_mv_src = MV_ENG_LIVE;   /* test=JIT → LIVE · test=HV → HV */
int g_mv_dst = MV_ENG_HV;     /* ref=HV|JIT                   */
static oracle_dirty_t g_od_a; /* SOURCE-leg dirtied-page set (roll back before the TARGET leg) */

/* Per-case RFLAGS trace for the no-undefined inventory: the region's input seed,
 * the jit result, the HV result.  Logged on a mismatch ([mv-seed]) so the
 * offline classifier can tell, per undefined bit, whether HV's value tracks the
 * SEED (HV leaves it stale → jit must stop computing it) or is computed
 * (constant / operand-function → jit must compute it bit-identically).  Also
 * the determinism probe: identical input (fixed PRNG seed) across two runs must
 * yield identical seed/i/n triples, else the HV bit is itself non-deterministic. */
static UINT64       mv_seed_rf, mv_i_rf, mv_n_rf;
static UINT64       mv_seed_ax;   /* region input AX — BCD undef-bit RE: HV's
                                   * AAA/AAS SF/ZF/PF source is operand-dependent (≠ Bochs). */
/* mv_ncase/mv_nmis: defined up at jit_set_markverify (off-summary) */

/* HV-replay the region from the restored base to the END marker.  Reuse the
 * canonical exit dispatcher (vcpu_handle_exit) — the same one vcpu_run's loop
 * uses — so CPUID/RDTSC/MSR/HLT and every other emulated exit are serviced
 * exactly as a normal VM step would (a hand-rolled subset here silently dropped
 * CPUID, fabricating a divergence the oracle then mis-reported).  The codebuf's
 * END-marker OUT is an IOIO that vcpu_handle_exit routes through ioport_dispatch,
 * setting g_verify_marker=2; that's our stop.  Bail on a fatal exit (compare
 * flags the incomplete region).  The COM runs IF=0 + tsc_pause, so no guest IRQ
 * is generated — matching jit's frozen pass. */
static void mv_hv_replay(vcpu_t *v)
{
    g_verify_marker = 0;
    /* Host-interrupt draining is DELEGATED to vcpu_handle_exit, exactly as the
     * vcpu_run loop does it.  (The bare-metal host-IF handoff that stood here —
     * sti for the replay, cli back for the jit caller — is gone with the EFI
     * path: on the pivot KVM_RUN manages host interrupts.) */
    for (UINT32 tries = 0; tries < 2000000u; tries++) {
        /* (지연 스파크는 휠의 엣지가 익힌다 — guest_debug_port.c §spark.  여기서 폴링하지 않는다.) */
        /* Pre-VMRUN IRQ injection — the replay-loop twin of vcpu_run's dispatch step
         * (vcpu.c).  An irq-class region SPARKS lines mid-region (the replayed OUT
         * re-raises them); without arming the injection here the replay's guest spins
         * forever in its consume-poll loop.  Cheap dirty-flag gate, so IRQ-free regions
         * skip it. */
        if (pic_consume_irq_dirty())
            try_irq_dispatch_bsp();
        v->ops->vmrun(v);
        vm_exit_result_t r = vcpu_handle_exit(v);
        if (g_verify_marker == 2) break;   /* END marker reached */
        if (r.fatal) break;                /* unrecoverable — compare flags it */
    }
}

/* Restore the captured START baseline (hw_state + baseline GPRs + roll back the pages
 * `d` dirtied) so the next leg re-runs from the identical input state. */
static void mv_restore_baseline(vcpu_t *v, const oracle_dirty_t *d)
{
    v->ops->load_hw_state(v, diff_base);
    for (int g = VM_GPR_RBX; g <= VM_GPR_RBP; g++)   /* baseline GPRs → live backend file (kvm_regs on the pivot) */
        v->ops->set_gpr(v, g, ((UINT64 *)&mv_base_g)[g]);
    oracle_restore(d);
    /* Page-table/TLB coherence across the restore is the REGION's own responsibility,
     * not the harness's: a paging test must place its TLB-establishing flush (mov cr3 /
     * invlpg) INSIDE the marked region so every replay leg re-executes it and each engine
     * flushes its OWN (un-migratable) TLB — JIT SW vs CPU HW — before the first access.
     * The two TLBs are not in the snapshot and cannot be synced (x86 has no TLB-entry
     * inject), so a harness-side flush could only touch the JIT SW TLB and left the HV
     * leg's CPU TLB alone → an asymmetric stale-vs-fresh split → flaky #PF-vs-resolve.
     * (Was a blanket tlb_flush_all() here, commit 02497c2; removed once tcpumemu moved
     * its START marker before the mov cr3 so the flush lives in-region.) */
}

/* Run one HV (native VMRUN) leg of the region to the END marker, then full-snapshot it. */
static EFI_STATUS mv_hv_leg(vcpu_t *v, UINT8 *snap, UINT64 *sz)
{
    g_mv_replaying = TRUE;             /* HV-side 0xE9 = this region's END marker */
    mv_hv_replay(v);
    g_mv_replaying = FALSE;
    jit_note_vm_step();             /* native excursion: the next jit/JIT leg must reconcile its
                                        * caches (dcache/JIT-block flush, SW TLB on CR change) exactly
                                        * as vcpu_run does — mv_hv_replay is a VM step too. */
    return snapshot_save_mem(snap, DIFF_SNAP_CAP, sz);
}

/* Run one JIT leg of the region from the baseline to the END marker — JIT 창을 마커가 끝낼 때까지 거듭 연다
 * (창은 HW 백엔드의 상태에서 들어가 거기로 내보낸다), then full-snapshot it. */
static EFI_STATUS mv_jit_leg(vcpu_t *v, UINT8 *snap, UINT64 *sz)
{
    g_mv_replaying = TRUE;             /* JIT-side 0xE9 = this region's END marker */
    g_verify_marker = 0;
    for (UINT32 tries = 0; tries < 2000000u && g_verify_marker != 2; tries++) {
        g_jit_backend.enter(v);
        (void)g_jit_backend.step(v);
        g_jit_backend.leave(v);
    }
    g_mv_replaying = FALSE;
    return snapshot_save_mem(snap, DIFF_SNAP_CAP, sz);
}

/* Run one leg with the selected engine (HV replay or JIT replay) from the baseline. */
static EFI_STATUS mv_run_leg(vcpu_t *v, int engine, UINT8 *snap, UINT64 *sz)
{
    return (engine == MV_ENG_JIT) ? mv_jit_leg(v, snap, sz) : mv_hv_leg(v, snap, sz);
}

void markverify_marker(vcpu_t *v)
{
    int m = g_verify_marker;
    g_verify_marker = 0;
    /* 창 경계다 — 엔진이 상태를 HW 백엔드(v->ops)에 이미 내보냈다.  save/load_hw_state · vmrun 이 그대로 읽는다. */
    if (m == 1) {                                   /* START: capture the base for the restore */
        if (oracle_mem_init() && oracle_capture_base() && diff_snap_init()) {
            v->ops->save_hw_state(v, diff_base);
            /* Capture the GPR baseline through the backend accessors, NOT v->gprs:
             * on the KVM pivot the live GPRs are in kvm_regs and v->gprs is stale
             * (the engine's store at the window end wrote them via set_gpr → kvm_regs).
             * Same v->gprs-vs-kvm_regs trap commit 9117404 fixed in load/store_cpu. */
            for (int g = VM_GPR_RBX; g <= VM_GPR_RBP; g++)
                ((UINT64 *)&mv_base_g)[g] = v->ops->get_gpr(v, g);
            mv_seed_rf = vcpu_rflags(v);            /* region input seed flags */
            mv_seed_ax = vcpu_rax(v);               /* region input AX (BCD RE) */
            g_mv_lastcnt = 0xFFFFFFFFu;             /* sentinel: set by a shift/SHLD insn this region */
            g_mv_lastimm = 0xFFFFFFFFu;             /* sentinel: set by an AAD/AAM insn this region */
            mv_in_region = TRUE;
        } else {
            /* No silent skip: a failed setup means the region is NOT verified, which
             * would read as a false PASS (no mismatch reported). */
            serial_print("[markverify] START setup FAILED (oracle/snapshot alloc) — region NOT verified\n");
        }
        return;
    }
    if (m != 2 || !mv_in_region) return;
    mv_in_region = FALSE;

    /* Capture the live run's result + dirty set — the SOURCE snapshot when
     * src=live, and (always) the rollback set to reach the START baseline. */
    mv_i_rf = vcpu_rflags(v);                       /* SOURCE-leg result flags (live) */
    oracle_collect_dirty(&g_od_i);                  /* live run's writes */
    UINT64     sa = 0, sb = 0;
    EFI_STATUS st_i, st_n;

    /* SOURCE leg → g_diff_snap_si.  LIVE = the run just captured; HV/JIT = a bounded
     * replay from the baseline (roll the live writes back first). */
    if (g_mv_src == MV_ENG_LIVE) {
        st_i = snapshot_save_mem(g_diff_snap_si, DIFF_SNAP_CAP, &sa);
        mv_restore_baseline(v, &g_od_i);            /* undo live → baseline for the TARGET leg */
    } else {
        mv_restore_baseline(v, &g_od_i);            /* discard live → baseline */
        st_i = mv_run_leg(v, g_mv_src, g_diff_snap_si, &sa);
        oracle_collect_dirty(&g_od_a);              /* SOURCE leg's writes */
        mv_restore_baseline(v, &g_od_a);            /* → baseline (identical input for TARGET) */
    }
    /* TARGET leg → g_diff_snap_sn (bounded replay from the same baseline). */
    st_n = mv_run_leg(v, g_mv_dst, g_diff_snap_sn, &sb);
    g_verify_marker = 0;                            /* 레그가 멈춘 END 는 소비됐다 */

    /* TARGET 결과(HW 백엔드)가 곧 재개 지점이다 — 다음 창이 거기서 싣는다. */
    mv_n_rf = vcpu_rflags(v);

    /* ZERO-TOLERANCE compare: snapshot_mem_equal reports the first divergence
     * ([snapcmp] DIFF @ off / section / field) over the WHOLE snapshot — RAM,
     * devices, every hw_state field.  No DR6/TF/IF/MXCSR/seg-G/undef/dead-stack
     * carve-outs; any divergence is a real finding (drive a test-mode bit-parity fix). */
    mv_ncase++;
    if (mv_ncase == 1)                              /* 캠페인이 «대조 0 건» 을 PASS 로 읽지 않게 — 첫 대조의 증거 */
        serial_print("[markverify] first case compared\n");
    if ((mv_ncase % 100u) == 0)
        serial_printf("[markverify] %d cases...\n", (UINT64)mv_ncase);
    if (EFI_ERROR(st_i) || EFI_ERROR(st_n)) {
        serial_printf("[markverify] case=%d snapshot save FAILED (i=%x n=%x) — not compared\n",
                      (UINT64)mv_ncase, (UINT64)st_i, (UINT64)st_n);
        return;
    }
    if (!snapshot_mem_equal(g_diff_snap_si, sa, g_diff_snap_sn, sb)) {
        mv_nmis++;
        serial_printf("[mv-seed] case=%d seed=%x i=%x n=%x cnt=%d ax=%x imm=%x\n",
                      (UINT64)mv_ncase, mv_seed_rf & 0xFFFFu, mv_i_rf & 0xFFFFu, mv_n_rf & 0xFFFFu,
                      (UINT64)(INT64)(INT32)g_mv_lastcnt, mv_seed_ax & 0xFFFFu,
                      (UINT64)(INT64)(INT32)g_mv_lastimm);
        serial_printf("[markverify] MISMATCH case=%d (see [snapcmp] above)\n", (UINT64)mv_ncase);
    }
}


/* ================================================================== *
 * Marker-bounded sweep (TESTCPU): compare the WHOLE instruction-under-test region
 * (full regs + memory, once per case) instead of per instruction.  The lite COM
 * brackets the codebuf call with VERIFY_START/END OUTs; this records the latest
 * marker for the differential to act on.  STUB — the differential engine (snapshot
 * at START → jit to END → reload → HV to END → compare) lands next; for now we
 * only confirm the markers reach us.  g_verify_marker: 0 none / 1 start / 2 end. */
volatile int g_verify_marker = 0;
static UINT16 g_verify_undef = 0;   /* form's undefined-flag mask (set just before START) */
void jit_verify_marker(BOOLEAN is_start)
{
    static BOOLEAN seen_start = FALSE, seen_end = FALSE;
    if (is_start && !seen_start) { serial_printf("[verify] region START marker seen (undef=%x)\n", (UINT64)g_verify_undef); seen_start = TRUE; }
    if (!is_start && !seen_end)  { serial_printf("[verify] region END marker seen\n");   seen_end = TRUE; }
    g_verify_marker = is_start ? 1 : 2;
}
void jit_verify_set_undef(UINT16 undef) { g_verify_undef = undef; }

/* jit side: an immediate-form OUT 0xE9 (E6 E9) during markverify is a region
 * marker.  Toggle: first = START, next = END.  DX-form 0xE9 (debug output) and any
 * 0xE9 outside markverify are NOT markers → FALSE, so the caller logs them. */
BOOLEAN jit_try_e9_marker(BOOLEAN is_imm_port)
{
    extern volatile int g_jit_exit;
    if (!g_markverify || !is_imm_port) return FALSE;
    /* ★표식은 C 고리만 본다 (`run.c` — 블록마다 `g_verify_marker`) — 드라이버 사슬 안에서 났으면 초인종으로 세운다.  markverify 는
     *   창 «안» 에서 무장되므로 START 가 드라이버 축에서 날 수 있다 (그동안은 표식 앞의 그림자가 우연히 홉을 C 로 내보냈다 — §shadow-hop
     *   뒤 tcpuv86p sweep 이 대조 0 건). */
    g_jit_exit = 1;
    if (g_mv_replaying) { g_verify_marker = 2; return TRUE; }    /* replay leg: its one 0xE9 = END (no toggle) */
    g_e9_region = !g_e9_region;
    jit_verify_marker(g_e9_region);   /* TRUE = START (region opened), FALSE = END */
    return TRUE;
}

/* HV side (HV replay leg): the replayed window reaches exactly one 0xE9 — that region's
 * END marker (no debug output / cpbp inside it) — so any 0xE9 while replaying is the
 * END the replay loop waits for.  Called from vcpu.c's IOIO path; outside a replay it
 * returns FALSE so the 0xE9 routes to the e9 log as usual. */
BOOLEAN jit_mv_hv_marker_hit(void)
{
    if (!g_mv_replaying) return FALSE;
    g_verify_marker = 2;
    return TRUE;
}