/*
 * handlers.c — the scalar op-handler leaves of the JIT CPU.
 *
 * Contents: the operand / stack / string / ALU exec helpers (lmem_*, lop_*,
 * stack_*, str_*, do_add/sub/div/...), the 68 ih_* scalar handler leaves (each
 * ih_xxx(v,c,ilen,mode,...) -> step_res_t, CALLed by the JIT block as a leaf),
 * and jit_scalar_entry (the mnemonic+shape -> ih_ recipe dispatch).  Moving
 * jit_scalar_entry here internalizes the ih_ set; only the handful the JIT emit
 * bakes directly (ih_pop/push/hlt/callf/jmpf/retf) + the helpers stay exposed.
 *
 * The PM descriptor walk (pm_seg_walk_* / pm_check_cs / load_seg_protected_ex) and
 * the IRQ-deliver / e9-marker helpers it calls stay in jit.c for now (region C
 * / run — move in #5/#6); reached back via jit_internal.h.
 */
#include <stdio.h>            /* sscanf — 노브 파싱 */
#include "tools/debug/debug_printf.h"   /* DBG_CLASSES gates */
#include "guest/cpu/x86/jit/jit_engine.h"
#include "guest/cpu/x86/jit/jit_internal.h"  /* shared decode vocab + de-static'd cross-file handles */
#include "guest/command.h"
#include "guest/cpu/x86/vm/vcpu.h"      /* vcpu_handle_exit — canonical VMEXIT dispatcher (mv_hv_replay) */
#include "guest/cpuid/cpuid.h"
#include "guest/cpu/x86/msr_emu.h"
#include "guest/cpu/x86/cpu_clock.h"   /* gtsc_read — RDTSC (§guest-tsc) */
#include "guest/cpu/x86/timing/cpu_timing.h"   /* cpu_timing_ev_t — §pacer 사건 비용 */
#include "guest/ioport.h"
#include "guest/mmio.h"
#include "fs/meta.h"            /* meta_log_flush — bare-metal jit post-mortem */
#include "tools/debug/config.h" /* DEBUG_META_LOG */
#include "guest/pic/pic.h"
#include "guest/debug/irqev.h"   /* irqev_dlv — comprehensive IRQ/PIC event ring */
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
#include "guest/debug/wwatch.h"  /* wwatch_store — 게스트 선형 쓰기 워치포인트 */
#include "guest/debug/jitrr.h"   /* JIT_RECORD/REPLAY — RDTSC·RDMSR 값 */
/* Protected-mode data/stack segment ACCESS check (Bochs read/write_virtual_checks):
 * the logical->linear step of a memory operand.  Raises a fault when the descriptor
 * does not permit the access:
 *   - WRITE to a non-writable segment — a read-only data segment (W=0) or a code
 *     segment — → #GP(0) (data) / #SS(0) (stack).                   [increment ②]
 *   - operand byte range [off, off+w-1] outside the segment limit → #GP/#SS.
 *                                                                    [increment ①]
 * Recorded via pm_fault (g_pmflt), delivered in-jit by jit_deliver_pending, RIP
 * unadvanced (fault = restart), exactly like the #PF (g_pgflt) twin.  Exemptions:
 *   - operand outside the segment limit → #GP/#SS, with the bound EXPAND-DOWN aware
 *     (valid range (limit, upper] instead of [0, limit]).            [increments ①③]
 *   - REAL MODE (PE=0): the CACHED limit and direction apply — [0, limit], or (limit, upper]
 *     for a cached expand-down data segment (a PM expand-down SS carried back into real mode
 *     keeps working that way on silicon); outside is #GP(0) (#SS(0) for SS).  P, type and W
 *     are not checked.  "Unreal mode" works because the
 *     cached limit is 4G-1, not because the check is skipped: HIMEMX's move takes the
 *     #GP on a 64K-limit segment on purpose and turns unreal in the handler.
 *     ★V86 is NOT exempt: its limit is architecturally 0xFFFF (load_seg_realmode
 *     forces it) and an offset past it IS #GP(0) — Bochs write_virtual_checks does
 *     not special-case v8086 either, it just tests the cached limit.  Lumping V86
 *     in with real was the bug: seg_is_realmode_style answers "is the base sel<<4",
 *     which is a different question from "may the limit be ignored".
 * Returns the fault vector (13 #GP / 12 #SS), or 0 when the access is permitted. */
/* The check itself, over (segment, offset, width) — so the
 * IMPLICIT stack accesses (stack_write / stack_read / stack_probe, which have no
 * operand descriptor) run the SAME code rather than a re-derived copy of it.  seg_limit_vec
 * below is now a thin wrapper that lowers L into these three arguments. */
UINT8 seg_access_vec(jit_cpu_t *c, UINT8 seg_idx, UINT32 off, UINT32 width,
                     BOOLEAN is_write)   /* de-static: jit/fpu.c (x87 mem 폼, 2026-09-18) */
{
    UINT16 ar = c->seg[seg_idx].attrib;
    UINT8  fault = (seg_idx == VM_SEG_SS) ? 12u : 13u;          /* #SS(0) : #GP(0) */
    if (c->cr0 & 1u) {                                          /* PM/V86 — P · W (real mode skips both, see above) */
    /* USABLE first [increment ⓪].  A segment register loaded with a NULL selector
     * is architecturally legal — the load does not fault, it marks the register
     * unusable — but "any subsequent attempt to reference a memory operand
     * through that segment register generates #GP(0)" (SDM 3.4.2).  Our null
     * load (load_seg_protected_ex) sets attrib = 0 and, hardware-true, RETAINS
     * the previous base/limit; without this check the retained base/limit sail
     * through the limit test below and the access reads STALE memory instead of
     * faulting.  attrib bit 7 is the descriptor P bit, and a successful PM walk
     * always leaves it set (pm_seg_walk_data rejects P=0 with #NP), so this
     * gates exactly the unusable case.  Found by tcpusegc (2026-08-26) as an
     * jit-vs-HV divergence: the golden leg #GP(0)s, we returned 0xA5. */
    if ((ar & 0x80u) == 0) return fault;
    /* WRITE permission: only a writable data segment (S=1, code bit=0, W=1) accepts a
     * store; a read-only data segment or any code segment faults.  [increment ②] */
    if (is_write && !(((ar & 0x18u) == 0x10u) && (ar & 0x02u)))
        return fault;
    }
    UINT32 lim = c->seg[seg_idx].limit;
    UINT32 wm1 = width - 1u;
    if (((ar & 0x18u) == 0x10u) && (ar & 0x04u)) {
        /* EXPAND-DOWN data segment (S=1, code bit=0, E=1) [increment ③]: the limit is
         * a LOWER bound — valid offsets are (limit, upper], upper = 0xFFFF / 0xFFFFFFFF
         * per the B/D bit (via the backend's seg_db_bit attrib position).  Fault if at
         * or below limit, above upper, or the w-byte access doesn't fit below upper
         * (Bochs read/write_virtual_checks). */
        UINT32 upper = (g_hw_ops && (ar & (1u << g_hw_ops->seg_db_bit))) ? 0xFFFFFFFFu : 0xFFFFu;
        if (off <= lim || off > upper || (upper - off) < wm1)
            return fault;
        return 0;
    }
    /* expand-up [increment ①]: valid offsets are [0, limit]. */
    if ((UINT64)off + (UINT64)wm1 > (UINT64)lim)
        return fault;
    return 0;
}

/* Lowered effective-address — seg base + lowered offset, no Zydis re-parse.
 *
 * ★is_write is mandatory because this used to translate with the presence-only
 * xlate(): U/S, R/W and CR0.WP were never consulted, so a far-pointer fetch from
 * a supervisor-only page at CPL3 (every direct caller below) was performed
 * instead of faulting — the defect class `951b3723` closed on the string path.
 * lmem_get/put reach here only AFTER xlate_data returned PG_FALLBACK, which now
 * permission-checks the 4 MB case itself and leaves page-spanning to the split
 * path; the direct callers had no check at all. */
/* ★★core 는 «세그먼트 · 폭 · 이미 계산된 오프셋» 셋만 받는다.
 *   주소 «필드» 는 여기 없다 — 그건 `lmem_off_f` 의 몫이고, 이 함수는 그 결과에
 *   세그먼트 베이스를 더해 번역할 뿐이다.  ∴ 그릇 판을 붙일 때 인자가 안 늘어난다. */
BOOLEAN lmem_ea_o(jit_cpu_t *c, UINT8 seg_idx, UINT32 width, UINT64 off,
                  BOOLEAN is_write, UINT32 *gpa, UINT32 *wout)
{
    UINT64 lin = c->seg[seg_idx].base + off;
    *wout = width;
    pg_res_t pr = xlate_data(c, (UINT32)lin, width, is_write, gpa);
    if (pr == PG_FAULT)    return FALSE;                  /* g_pgflt set */
    if (pr == PG_FALLBACK) return xlate(c, (UINT32)lin, width, gpa);
    return TRUE;
}

/* Alignment-check (#AC, vector 17, error code always 0): a MISALIGNED data access
 * at CPL3 with CR0.AM=1 AND EFLAGS.AC=1 faults.  #AC is a LOW-priority fault — it
 * sits below #GP/#SS (segment) and #PF (paging) in the SDM exception hierarchy —
 * so lmem_get/lmem_put invoke this ONLY at a success exit (fast-path TLB hit, the
 * page-span leg, or after xlate_data returns PG_OK): every higher-priority fault
 * has already been ruled out, and no state has been committed yet (fault = restart).
 * `w` is the operand's natural size (L->width); the check is the natural-boundary
 * test lin & (w-1).  Supervisor (CPL<3) never #ACs; byte accesses (w=1) never do.
 * Delivered via pm_fault like the segment faults, so the caller's PMSEG_FAULT ->
 * pm_deliver_fault path pushes the 0 error code exactly as the CPU (and KVM) do. */
/* Side-effect-free predicate: would this w-byte access at linear `lin` raise #AC?
 * (CPL3 + CR0.AM + EFLAGS.AC + natural-boundary misalignment.)  Split out from
 * ac_check so the stack/string handlers can gate a #PF-priority pre-probe on it
 * WITHOUT prematurely arming pm_fault — #AC is lower priority than #PF/#GP/#SS, so
 * a caller whose page-not-present fault is delivered by the VM must rule that out
 * (stack_probe / str_probe) before committing to #AC. */
BOOLEAN ac_misaligned(jit_cpu_t *c, UINT32 lin, UINT32 w)
{
    /* ★★«자연 경계가 없는 폭» 은 이 판정을 못 한다.  `lin & (w-1)` 은 w 가 2 의
     *   거듭제곱일 때만 경계 검사이고, 먼 포인터의 6(m16:32)에서는 `w-1 = 5` 가
     *   마스크가 아니라 **아무 뜻 없는 비트열**이다.  정본(`do_lxs`)도 그 자리에서
     *   #AC 를 안 본다 — `lmem_ea` + `mem_read` 이거나 `lin_read_split` 이다.
     *   ∴ 여기서 「아니다」를 낸다.  「거절 > 침묵」의 그 자리. */
    if (w != 1u && w != 2u && w != 4u && w != 8u) return FALSE;
    return c->cpl == 3 && (c->cr0 & (1ull << 18)) && (c->rflags & (1ull << 18))
        && (lin & (w - 1u));
}
static BOOLEAN ac_check(jit_cpu_t *c, UINT32 lin, UINT32 w)
{
    if (ac_misaligned(c, lin, w)) {
        pm_fault(17, 0);
        return TRUE;
    }
    return FALSE;
}

/* Memory-operand read/write bodies (extracted from lop_read/lop_write's LOP_MEM
 * case so the §5-form-specialized handlers can reach them DIRECTLY — without the
 * per-execute kind-switch whose data-dependent mispredict is the operand-path
 * cost the profiler isolated).  Behaviour is byte-identical to the inlined case:
 * #PF classification (g_pgflt for in-jit delivery), PG_FALLBACK spanning, MMIO
 * routing.  lop_read/lop_write below now just dispatch into these. */
/* ★§rmw-intent — RMW(`add [mem],reg`)의 «목적지 읽기» 는 쓰기 의도로 발급한다.
 *
 * 실리콘은 RMW 를 쓰기 의도로 «한 번» 검사한다.  우리가 읽기 의도로 먼저 읽으면
 * 읽기 전용 페이지에서 (a) 읽기가 통과하며 **A 를 세우고** (b) 계산이 돌아
 * **산술 플래그를 남긴** 뒤에야 쓰기가 폴트한다 — 둘 다 실리콘과 다르고, 둘 다
 * `tcpumemp` 의 `roa_*` 폼이 관측한다.  ∴ 이것은 최적화가 아니라 정확성이다.
 *
 * `wr=TRUE` 면 세그먼트 검사·페이지 검사가 쓰기 권한을 요구하므로 폴트가 읽기 «전» 에
 * 나고, `xlate_data` 는 폴트 시 `tlb_touch_ad` 에 닿지 않으므로 A 도 안 선다.
 * ★§fast 게이트는 `dirty` 와 «rw» 를 둘 다 본다 (12-16 §rmw-dirty-ro).  전에는 dirty 를 쓰기 권한의 대리로만 썼는데 틀렸다:
 *   fork 는 이미 쓴 페이지를 D=1 인 채 읽기 전용으로 돌린다 (CoW).  그러면 이 읽기가 통과하고 본문이 돈 뒤 되쓰기가 폴트해
 *   XCHG 의 레지스터 · RCR 의 CF 가 바뀐 채 명령이 다시 돌았다 — Debian (JIT_ONLY) systemd 가 glibc malloc 의
 *   list_lock 을 못 풀고 로그인 뒤 futex 에서 영영 멈췄다. */
/* ★★core 가 받는 것은 «세그먼트 · 폭 · 이미 계산된 오프셋» 셋이다
 *   (`lmem_ea_o` 와 같은 모양).  주소 «필드» 는 여기 없다 — 그건 `lmem_off_*` 의
 *   몫이고, 그래서 그릇 판(`_j`)이 같은 본문을 쓴다.
 * ★옛 본문은 오프셋을 두 번 셌다 (한계 검사 안에서 한 번, `lin` 에서 한 번).
 *   부르는 쪽이 한 번 세어 넘기므로 한 번이 된다 — 그 사이에 게스트 상태가 바뀌지
 *   않으므로 관측이 같다. */
BOOLEAN lmem_get_core(jit_cpu_t *c, UINT8 seg, UINT32 w, UINT64 off,
                      UINT64 *out, BOOLEAN wr)
{
    UINT32 gpa;
    UINT8 lv = seg_access_vec(c, seg, (UINT32)off, w, wr);           /* PM segment access → #GP/#SS (axis-1) */
    if (lv) { pm_fault(lv, 0); return FALSE; }
    UINT32 lin = (UINT32)(c->seg[seg].base + off);
    /* §rwatch — 읽기 워치포인트.  읽기 워치 무장 시 §load-native 가 모든 읽기(RMW 되돌림 포함)를
     * 이 정본 깔때기로 보낸다(mem_get proc 의 load_native_off).  «누가 X 를 읽나»(cs:eip)가 핵심 —
     * 읽기 «전» 이라 값은 아직 없다.  seg 검사는 통과, #PF 는 아래서. */
    wwatch_load(lin, w, 0, c->seg[VM_SEG_CS].selector, (UINT32)c->rip,
                (UINT32)c->gpr[0], (UINT32)c->gpr[1], (UINT32)c->gpr[2]);
    /* §fast: static-RAM page, translation cached & A-promoted, within one
     * page, read-permitted → read straight through the cached host pointer,
     * bypassing xlate_data + mmio_is_mmio + mem_read*.  Byte-identical: hostpg+off
     * is the same guest byte mem_read* reaches, and A is already set.
     * PG=0 too: the identity entry (§tlb-identity, mmu.c) is A=D=1 · rw=us=1 and dies
     * with every PG/A20/CR3 change, so the same checks hold. */
    if (((lin & 0xFFFu) + w) <= 0x1000u) {
        tlb_ent_t *h = tlb_lookup(lin);
        if (h && (h->fast & (wr ? TLB_FAST_W : TLB_FAST_R)) && h->accessed && (!wr || h->dirty)
            && !((c->cpl == 3) && !h->us)
            && !(wr && !h->rw && (c->cpl == 3 || (c->cr0 & (1ull << 16))))) {   /* §rmw-dirty-ro */
            const UINT8 *p = h->hostpg + (lin & 0xFFFu);
            if (ac_check(c, lin, w)) return FALSE;    /* #AC (low prio): page OK */
            *out = (w == 1) ? *p : (w == 2) ? *(const UINT16 *)p
                 : (w == 6) ? ((UINT64)*(const UINT32 *)p            /* ★먼 포인터 */
                               | ((UINT64)*(const UINT16 *)(p + 4) << 32))
                 : (w == 8) ? *(const UINT64 *)p                      /* ★R3 ⓚ — CMPXCHG8B m64 */
                 : *(const UINT32 *)p;
            return TRUE;
        }
    }
    pg_res_t pr = xlate_data(c, lin, w, wr, &gpa);
    if (pr == PG_FAULT)  return FALSE;            /* g_pgflt set; handler delivers */
    if (pr == PG_FALLBACK) {
        if (!lmem_ea_o(c, seg, w, off, wr, &gpa, &w)) {
            if (((lin & 0xFFFu) + w) <= 0x1000u) return FALSE;  /* genuine xlate fail */
            if (ac_check(c, lin, w)) return FALSE;             /* #AC: spanning ⇒ misaligned */
            return lin_read_split(c, lin, w, out, wr);         /* page-spanning */
        }
    }
    if (ac_check(c, lin, w)) return FALSE;     /* #AC (low prio): #PF already ruled out */
    if (mmio_is_mmio(gpa, FALSE)) {
        UINT32 mv = 0;
        /* ★폭 6(먼 포인터)은 장치 사이클로 «못 낸다» — 버스에 6 바이트 주기가 없다.
         *   정본은 이 자리에서 `mem_read32`+`mem_read16` 으로 **RAM 을 읽는다**(장치에
         *   안 닿는다).  둘 중 무엇도 이 함수가 흉내낼 것이 아니므로 거절하고,
         *   부르는 쪽이 폴백해 정본이 제 방식대로 하게 둔다. */
        if (w == 6u) return FALSE;
        {   const UINT8 *hp = mmio_direct_span(gpa, w, FALSE);   /* §vram-direct — 메모리 + 버스 값 */
            if (hp) { UINT64 v_ = 0; __builtin_memcpy(&v_, hp, w); *out = v_; return TRUE; } }
        if (w == 8u) {                                /* ★§dev-m64 — dword 두 주기 (mmio.h) */
            jit_dev_enter(); *out = mmio_dev_read64(gpa); jit_dev_leave();
            return TRUE;
        }
        jit_dev_enter(); mmio_try_access(gpa, FALSE, w, &mv); jit_dev_leave();
        *out = mv; return TRUE;
    }
    *out = (w == 1) ? mem_read8(gpa) : (w == 2) ? mem_read16(gpa)
         : (w == 6) ? ((UINT64)mem_read32(gpa)                       /* ★먼 포인터 */
                       | ((UINT64)mem_read16(gpa + 4u) << 32))
         : (w == 8) ? ((UINT64)mem_read32(gpa)                       /* ★R3 ⓚ — m64 */
                       | ((UINT64)mem_read32(gpa + 4u) << 32))
         : mem_read32(gpa);
    return TRUE;
}

/* ── ★★어댑터 넷 — 표현마다 하나, 본문은 위 core 하나다 ────────────────────
 *
 * ★`jea_t` 는 `shift`(로그)를 싣고 `lmem_off_f` 는 `scale`(곱수)을 받는다 — 변환이
 *   여기 한 줄이다.  두 표현 중 어느 쪽도 규칙의 사본을 안 갖는다. */
/* ★★「값에 달린 주소」(§②③) — **더할 값을 `disp` 에 접는다.**
 *
 * 정본 `ih_bt_family` 가 하는 것과 **글자 그대로 같다** (`ml.disp += byte_disp`).
 * ★`disp` 에 접으면 주소 크기 마스킹이 **덧셈 뒤에** 걸린다 — 빠른 경로가
 *   `add esi, r9d` 뒤에 `and esi, 0xFFFF` 를 내는 것과 같은 순서다.  더한 «다음» 에
 *   접어야 addr16 에서 64 K 를 감는다.
 * ★인자는 `UINT32` 다 — 방출 코드가 32 비트 결과를 그대로 싣고 여기서 부호를 되살린다
 *   (`sar r32` 가 상위 절반을 0 으로 두므로 64 비트 mov 로 실어도 값이 안 상한다).
 * ★느린 겹만 이것을 쓴다.  빠른 경로는 호스트 명령 한 줄로 더하므로 여기 안 온다. */
/* ★정의는 `jit_internal.h` 에 있다 — `fpu.c` 의 staging 이 같은 한 벌을
 * 봐야 「그릇에서 오프셋을 세는 규칙」의 사본이 안 생긴다. */


/* ★그릇 판 — C2 의 입구. */
BOOLEAN lmem_get_ij(jit_cpu_t *c, const jea_t *j, UINT64 *out, BOOLEAN wr)
{ return lmem_get_core(c, j->seg, j->w, lmem_off_j(c, j), out, wr); }
/* ★「값에 달린 주소」 판 — 기존 판이 0 으로 위임하므로 규칙은 여전히 한 벌이다. */
BOOLEAN lmem_get_ij_add(jit_cpu_t *c, const jea_t *j, UINT64 *out, BOOLEAN wr,
                        UINT32 add)
{ return lmem_get_core(c, j->seg, j->w, lmem_off_j_add(c, j, add), out, wr); }
/* ★유효주소만 — 먼 포인터의 «걸침 없는» 빠른 길이 이걸 쓴다.
 *   `lmem_ea` 와 **같은 코어**(`lmem_ea_o`)로 간다 — 규칙의 사본이 아니다. */
BOOLEAN lmem_ea_j(jit_cpu_t *c, const jea_t *j, BOOLEAN is_write,
                  UINT32 *gpa, UINT32 *width)
{ return lmem_ea_o(c, j->seg, j->w, lmem_off_j(c, j), is_write, gpa, width); }
BOOLEAN lmem_get_j(jit_cpu_t *c, const jea_t *j, UINT64 *out)
{ return lmem_get_ij(c, j, out, FALSE); }
BOOLEAN lmem_get_j_add(jit_cpu_t *c, const jea_t *j, UINT64 *out, UINT32 add)
{ return lmem_get_ij_add(c, j, out, FALSE, add); }
/* Physical address of the store lmem_put just committed — read by jit.c's
 * lmem_put_jit wrapper, the ONLY caller allowed to turn a self-modifying store into
 * a block bail.  Plain lmem_put callers (JIT, and handlers invoked from
 * inside a block) never see a changed return value. */
UINT32 g_last_store_gpa, g_last_store_len, g_last_store_gpa2, g_last_store_len2;

/* §cpu-store-watch — name the guest store that reaches VRAM with NO device on
 * the path (JIT fast host-pointer store, or plain guest_pages[] RAM).
 * Every other §vram-watch probe lives inside a device handler and is therefore
 * blind to exactly these, which is how "no path wrote that rect" gets concluded
 * about a rect the guest is painting.  Probe body is in vbe.c (VRAM base is in
 * scope there); this is the hot-path gate — one static int when unarmed. */
void osa_cpu_store_probe(const UINT8 *hostp, UINT32 lin, UINT32 gpa,
                         UINT32 w, UINT64 val, UINT16 cs, UINT32 rip);
static inline void osa_store_watch(const UINT8 *hostp, UINT32 lin, UINT32 gpa,
                                   UINT32 w, UINT64 val, const jit_cpu_t *c)
{
    static int armed = -1;
    if (armed < 0) { const char *e = getenv("VRAM_WATCH"); armed = (e && *e) ? 1 : 0; }
    if (!armed) return;
    osa_cpu_store_probe(hostp, lin, gpa, w, val,
                        c->seg[VM_SEG_CS].selector, (UINT32)c->rip);
}

/* ★★쓰기 쪽 core.  받는 셋은 읽기와 같다. */
BOOLEAN lmem_put_core(jit_cpu_t *c, UINT8 seg, UINT32 w, UINT64 off, UINT64 val)
{
    UINT32 gpa;
    UINT8 lv = seg_access_vec(c, seg, (UINT32)off, w, TRUE);         /* PM segment access (write) → #GP/#SS (axis-1) */
    if (lv) { pm_fault(lv, 0); return FALSE; }
    UINT32 lin = (UINT32)(c->seg[seg].base + off);
    /* §wwatch — lmem_put_core 는 쓰기의 정본 깔때기다: 느린 길(미스·폴트)로 오거나,
     * store observer 무장 시 «모든» 쓰기가 여기로 온다(mem_put proc 의 store_native_off 게이트가
     * 그리 보낸다).  그 한 자리라 워치포인트를 여기 둔다.  저장 «전» 에 찍어 #PF 시 유령 적중이 없다. */
    wwatch_store(lin, w, val, c->seg[VM_SEG_CS].selector, (UINT32)c->rip,
                 (UINT32)c->gpr[0], (UINT32)c->gpr[1], (UINT32)c->gpr[2]);
    /* §fast (WRITE) — paged static-RAM page, translation cached & A/D-promoted,
     * within one page, write-permitted → store straight through the cached host
     * pointer, bypassing xlate_data + mmio_is_mmio + mem_write*.  The fault gate is
     * the exact negation of xlate_data's TLB-hit write checks (uacc&!us, or
     * !rw&(uacc|wp)), and the h->dirty requirement means D is already promoted so
     * no PTE writeback is owed.  Unlike the read path it must still bump the SMC
     * generation stamp: mem_write* funnels every store through dc_note_write so a
     * write into a 128-byte line holding cached decodes marks them stale.  Skipping
     * it was the original deferral's tcpupf divergence — the test rebuilds and runs
     * self-modifying code (g_codebuf) each sweep case, so a fast store that did not
     * bump the stamp left the decode cache executing the PRE-write instruction,
     * producing a different access (and thus #PF outcome) than HW. */
    if (((lin & 0xFFFu) + w) <= 0x1000u) {                    /* PG=0 too — see lmem_get_core §fast */
        tlb_ent_t *h = tlb_lookup(lin);
        UINT8 uacc = (c->cpl == 3) ? 1u : 0u;
        UINT8 wp   = (c->cr0 & (1ull << 16)) ? 1u : 0u;
        if (h && (h->fast & TLB_FAST_W) && h->accessed && h->dirty &&
            !(uacc && !h->us) && !(!h->rw && (uacc || wp))) {
            UINT8 *p = h->hostpg + (lin & 0xFFFu);
            if (ac_check(c, lin, w)) return FALSE;   /* #AC (low prio): page OK, not yet committed */
            jit_last_store(h->frame | (lin & 0xFFFu), w);   /* self-modifying block guard (jit.c) */
            osa_store_watch(p, lin, h->frame | (lin & 0xFFFu), w, val, c);  /* §cpu-store-watch */
            pwatch_note(h->frame | (lin & 0xFFFu), w, val, "lmem_put fast");   /* §pwatch */
            if (w == 1) *p = (UINT8)val; else if (w == 2) *(UINT16 *)p = (UINT16)val;
            else if (w == 8) *(UINT64 *)p = val;              /* ★R3 ⓚ — CMPXCHG8B m64 */
            else *(UINT32 *)p = (UINT32)val;
            dc_note_write(h->frame | (lin & 0xFFFu), w);   /* SMC stamp — mem_write* parity */
            return TRUE;
        }
    }
    pg_res_t pr = xlate_data(c, lin, w, TRUE, &gpa);
    if (pr == PG_FAULT)  return FALSE;            /* g_pgflt set; handler delivers */
    if (pr == PG_FALLBACK) {
        if (!lmem_ea_o(c, seg, w, off, TRUE, &gpa, &w)) {
            if (((lin & 0xFFFu) + w) <= 0x1000u) return FALSE;  /* genuine xlate fail */
            if (ac_check(c, lin, w)) return FALSE;             /* #AC: spanning ⇒ misaligned */
            return lin_write_split(c, lin, w, val);             /* page-spanning */
        }
    }
    if (ac_check(c, lin, w)) return FALSE;     /* #AC (low prio): #PF already ruled out */
    jit_last_store(gpa, w);                          /* self-modifying block guard (jit.c) */
    if (mmio_is_mmio(gpa, TRUE)) {
        UINT32 mv = (UINT32)val;
        {   UINT8 *hp = mmio_direct_span(gpa, w, TRUE);           /* §vram-direct — 메모리 + 버스 값 */
            if (hp) { __builtin_memcpy(hp, &val, w); return TRUE; } }
        jit_dev_enter();
        if (w == 8u) mmio_dev_write64(gpa, val);      /* ★§dev-m64 — dword 두 주기 (mmio.h) */
        else         mmio_try_access(gpa, TRUE, w, &mv);
        jit_dev_leave();
        return TRUE;
    }
    /* §cpu-store-watch — plain-RAM store: no device on the path, so this is the
     * only place it can be named.  guest_pages[] is the same indirection
     * mem_write* uses, so the host address here IS the destination. */
    if (guest_pages && (gpa >> 12) < g_guest_num_pages && guest_pages[gpa >> 12])
        osa_store_watch(guest_pages[gpa >> 12] + (gpa & 0xFFFu), lin, gpa, w, val, c);
    if (w == 1) mem_write8(gpa, (UINT8)val);
    else if (w == 2) mem_write16(gpa, (UINT16)val);
    else if (w == 8) { mem_write32(gpa, (UINT32)val); mem_write32(gpa + 4u, (UINT32)(val >> 32)); }   /* ★R3 ⓚ */
    else mem_write32(gpa, (UINT32)val);
    return TRUE;
}

/* ★그릇 판 — C2 의 입구. */
BOOLEAN lmem_put_j(jit_cpu_t *c, const jea_t *j, UINT64 val)
{ return lmem_put_core(c, j->seg, j->w, lmem_off_j(c, j), val); }
BOOLEAN lmem_put_j_add(jit_cpu_t *c, const jea_t *j, UINT64 val, UINT32 add)
{ return lmem_put_core(c, j->seg, j->w, lmem_off_j_add(c, j, add), val); }

/* RIP advance for the scalar handlers (mode bit0 = is32 selects the 16/32-bit wrap). */
void advance_rip_s(jit_cpu_t *c, UINT8 ilen, UINT8 mode)
{
    if (mode & 1u) c->rip = (c->rip + ilen) & 0xFFFFFFFFu;
    else           c->rip = (c->rip & ~0xFFFFull) | ((c->rip + ilen) & 0xFFFFu);
}
void advance_rip(jit_cpu_t *c, const dcache_ent_t *e)  /* de-static: jit/fpu.c */
{
    advance_rip_s(c, e->ilen, e->mode);
}

/* String-op element access (real/V86).  Resolve a DS:SI/ES:DI LINEAR address to
 * a GPA (xlate: identity under PG=0, page-walk under V86 paging, page-straddle →
 * fail) and classify MMIO.  Mirrors operand_read/write: an MMIO target routes to
 * the device in live jit, but is rejected in the differential
 * (g_jit_no_device) so the native single-step takes the one device hit
 * (→ DIFF_DEVICE).  str_resolve has no side effects, so both endpoints of a
 * MOVS/CMPS can be resolved before any load/store — a fallback leaves the guest
 * untouched (jit_run commits c even on fallback). */
static BOOLEAN str_resolve(jit_cpu_t *c, UINT32 lin, UINT32 esz, BOOLEAN is_write,
                           UINT32 *gpa, BOOLEAN *is_mmio)
{
    /* ★Permission-CHECKED translation, exactly what lmem_get/put use.
     *
     * This used to call the presence-only xlate(): it walks to a frame and
     * returns TRUE whenever the PDE and PTE are present, never looking at U/S,
     * R/W or CR0.WP.  So a string element that the CPU must refuse — a ring-3
     * REP STOS into a supervisor-only page being the case that found this —
     * was executed instead of faulting, and the guest's #PF handler never ran.
     *
     * That is not a paging nicety.  A protected-mode OS arms handlers by taking
     * permission away from a page and doing the real work in the fault: Win95's
     * flat-framebuffer VxD maps a 4 MB window whose 64 KB chunks all alias ONE
     * banked aperture, keeps it supervisor-only, and programs the Cirrus bank
     * register from the #PF before resuming the store.  With the fault skipped
     * the store still lands — through whatever bank happened to be selected —
     * so the caption ✕ button and the message-box icon were painted 0x40000
     * away from the screen, and the screen kept its stale pixels.  The whole
     * symptom was one missing permission check.
     *
     * xlate_data records g_pgflt on PG_FAULT and the caller keeps RIP on the
     * string insn with the partial (E)SI/(E)DI/(E)CX written back, so delivery
     * restarts the element exactly as hardware would.  PG_FALLBACK (4 MB large
     * page) keeps the legacy presence-only path — the caller's STEP_FALLBACK
     * contract for it is unchanged. */
    pg_res_t pr = xlate_data(c, lin, esz, is_write, gpa);
    if (pr == PG_FAULT) return FALSE;                  /* g_pgflt set; caller delivers */
    if (pr == PG_FALLBACK && !xlate(c, lin, esz, gpa)) {
        UINT32 dphys;
        xlate_data(c, lin, esz, is_write, &dphys);     /* classify for delivery */
        return FALSE;
    }
    *is_mmio = mmio_is_mmio(*gpa, is_write);
    return TRUE;
}
static UINT64 str_load(UINT32 gpa, BOOLEAN is_mmio, UINT32 esz)
{
    if (is_mmio) {
        UINT32 mv = 0;
        {   const UINT8 *hp = mmio_direct_span(gpa, esz, FALSE);  /* §vram-direct */
            if (hp) { __builtin_memcpy(&mv, hp, esz); return mv; } }
        jit_dev_enter(); mmio_try_access(gpa, FALSE, esz, &mv); jit_dev_leave();
        return mv;
    }
    return (esz == 1) ? mem_read8(gpa) : (esz == 2) ? mem_read16(gpa) : mem_read32(gpa);
}
/* §cpu-store-watch (string form) — see str_store_ref.  Framebuffer-shaped
 * destinations only (legacy aperture / PCI high window); bounded. */
static void osa_string_store_watch(UINT32 gpa, UINT32 lin, UINT32 esz, UINT64 val,
                                   const jit_cpu_t *c)
{
    static int armed = -1;
    if (armed < 0) { const char *e = getenv("VRAM_WATCH"); armed = (e && *e) ? 1 : 0; }
    if (!armed) return;
    if (!((gpa >= 0xA0000u && gpa < 0xC0000u) || gpa >= 0xE0000000u)) return;
    /* Filter on the byte that ACTUALLY lands, not on the gpa — that is the whole
     * point: the gpa says "framebuffer window", guest_pages[] says where the
     * window currently points, and the gap between those two is the bug. */
    if (!guest_pages || (gpa >> 12) >= g_guest_num_pages || !guest_pages[gpa >> 12]) return;
    osa_cpu_store_probe(guest_pages[gpa >> 12] + (gpa & 0xFFFu), lin, gpa, esz, val,
                        c->seg[VM_SEG_CS].selector, (UINT32)c->rip);
}

static void str_store(UINT32 gpa, BOOLEAN is_mmio, UINT32 esz, UINT64 val)
{
    if (is_mmio) {
        UINT32 mv = (UINT32)val;
        {   UINT8 *hp = mmio_direct_span(gpa, esz, TRUE);         /* §vram-direct */
            if (hp) { __builtin_memcpy(hp, &mv, esz); return; } }
        jit_dev_enter(); mmio_try_access(gpa, TRUE, esz, &mv); jit_dev_leave();
        return;
    }
    if (esz == 1)      mem_write8 (gpa, (UINT8)val);
    else if (esz == 2) mem_write16(gpa, (UINT16)val);
    else               mem_write32(gpa, (UINT32)val);
}

/* Split-aware string element reference.  A word/dword element CAN straddle a
 * page boundary (unaligned (E)SI/(E)DI) — probe classifies the access (resolve
 * the gpa for the common in-page case, validate per-byte RAM translations for a
 * straddle) WITHOUT side effects, preserving ih_string's "resolve both endpoints
 * before any load/store" invariant; load/store then act on the probed ref. */
typedef struct { UINT32 gpa; BOOLEAN mmio, split; } str_ref_t;
static BOOLEAN str_probe(jit_cpu_t *c, UINT32 lin, UINT32 esz, BOOLEAN is_write, str_ref_t *r)
{
    tlb_ad_probe(c, lin, is_write);   /* §AD-fresh: drop a translation the guest remapped */
    r->split = ((lin & 0xFFFu) + esz) > 0x1000u;
    r->gpa = 0; r->mmio = FALSE;
    if (!r->split) return str_resolve(c, lin, esz, is_write, &r->gpa, &r->mmio);
    for (UINT32 i = 0; i < esz; i++) {                 /* straddle: classify per byte */
        UINT32 g;
        if (!xlate(c, lin + i, 1, &g)) {
            UINT32 dphys; xlate_data(c, lin + i, 1, is_write, &dphys);   /* #PF classify (CR2 = faulting byte) */
            return FALSE;
        }
        /* A device byte in a straddling element (e.g. a word at 0x9FFFF: RAM
         * low byte + VGA-window high byte — SR's mode-13 fill) is fine in
         * live jit — lin_read/write_split route it per byte — but the
         * differential keeps the device hit on the native step
         * (→ DIFF_DEVICE), like str_resolve. */
    }
    return TRUE;
}
static UINT64 str_load_ref(jit_cpu_t *c, const str_ref_t *r, UINT32 lin, UINT32 esz)
{
    /* A/D: the bare xlate in str_probe sets A only when it fills an entry; the
     * touch applies the data path's commit-time rule to the entry actually used.
     * The straddle path goes through lin_read_split -> xlate_data, which already
     * maintains A/D, so only the non-split fast path needs the explicit touch. */
    if (!r->split) { str_touch_ad(c, lin, FALSE); return str_load(r->gpa, r->mmio, esz); }
    UINT64 v = 0;
    if (!lin_read_split(c, lin, esz, &v, FALSE)) return 0;    /* probed: can't fail */
    return v;
}
static void str_store_ref(jit_cpu_t *c, const str_ref_t *r, UINT32 lin, UINT32 esz, UINT64 val)
{
    /* §wwatch — REP MOVS/STOS never reach lmem_put, so they need their own call.
     * Above the split test so both arms are covered. */
    wwatch_store(lin, esz, val, c->seg[VM_SEG_CS].selector, (UINT32)c->rip,
                 (UINT32)c->gpr[0], (UINT32)c->gpr[1], (UINT32)c->gpr[2]);
    /* A/D: a real write sets Accessed + Dirty on the destination PTE.  Without
     * this a REP MOVS/STOS relocating a page left D=0, so Windows 3.1 386-enhanced
     * mode's VMM (which drives V86 paging off the dirty bit) mishandled the page. */
    if (!r->split) {
        str_touch_ad(c, lin, TRUE);
        /* §cpu-store-watch (string form).  A REP MOVS into the framebuffer that
         * str_resolve classified as plain RAM writes through mem_write* with no
         * device on the path — invisible to every §vram-watch probe, which all
         * sit inside device handlers.  Name it here. */
        if (!r->mmio) osa_string_store_watch(r->gpa, lin, esz, val, c);
        str_store(r->gpa, r->mmio, esz, val);
        if (!r->mmio && jit_write_hits_cur_block(r->gpa, esz)) jit_selfmod_mark();   /* ★쓴 뒤 — 지금 블록이면 표식 */
        return;
    }
    lin_write_split(c, lin, esz, val);                 /* probed: can't fail */
    if (jit_write_hits_cur_block(g_last_store_gpa, g_last_store_len)
            || (g_last_store_len2 && jit_write_hits_cur_block(g_last_store_gpa2, g_last_store_len2))) jit_selfmod_mark();
}

/* ---- flag computation (arithmetic / logic) --------------------------- */

static UINT64 width_mask(UINT32 w) { return (w==1)?0xFFull:(w==2)?0xFFFFull:0xFFFFFFFFull; }
static UINT64 width_msb (UINT32 w) { return (w==1)?0x80ull:(w==2)?0x8000ull:0x80000000ull; }

/* PF reflects the parity of the low 8 bits of the result (set if even). */
static BOOLEAN parity_even(UINT64 r)
{
    UINT8 v = (UINT8)r; v ^= v >> 4; v ^= v >> 2; v ^= v >> 1;
    return !(v & 1);
}

/* SF/ZF/PF — common to every arithmetic & logical result. */
static void set_szp(jit_cpu_t *c, UINT64 res, UINT32 w)
{
    UINT64 r = res & width_mask(w);
    c->rflags &= ~(RFLAGS_ZF | RFLAGS_SF | RFLAGS_PF);
    if (r == 0)              c->rflags |= RFLAGS_ZF;
    if (r & width_msb(w))    c->rflags |= RFLAGS_SF;
    if (parity_even(r))      c->rflags |= RFLAGS_PF;
}

static UINT64 do_sub(jit_cpu_t *c, UINT64 a, UINT64 b, UINT32 w)
{
    UINT64 m = width_mask(w), msb = width_msb(w);
    a &= m; b &= m; UINT64 res = (a - b) & m;
    set_szp(c, res, w);
    c->rflags &= ~(RFLAGS_CF | RFLAGS_AF | RFLAGS_OF);
    if (a < b)                             c->rflags |= RFLAGS_CF;   /* borrow */
    if ((a ^ b ^ res) & 0x10)              c->rflags |= RFLAGS_AF;
    if ((a ^ b) & (a ^ res) & msb)         c->rflags |= RFLAGS_OF;
    return res;
}

/* ADC / SBB — ADD/SUB with carry-/borrow-in (the current CF). */


/* AND/OR/XOR/TEST: CF=OF=0, SF/ZF/PF per result, AF architecturally undefined.
 * No-undefined (oracle): the HV silicon clears AF to 0 on a logic op (markverify
 * inventory 2026-06-10: HV AF=0 across every diverging case, never operand-
 * dependent).  Off-path leaves AF stale and flags it for the irq-delivery oracle. */

/* INC/DEC: like ADD/SUB by 1, but CF is preserved (not affected). */


/* (do_shiftrot + sr_op_t removed: the scalar shift/rotate path is gone — every SHL/SHR/
 * SAR/ROL/ROR/RCL/RCR form is emitted inline by emit_shift, computing flags off host
 * EFLAGS, so no software shift/rotate engine is reachable.) */

/* One-operand MUL/IMUL: accumulator(AL/AX/EAX) * src → AX / DX:AX / EDX:EAX.
 * CF=OF=1 iff the upper half carries significant bits (unsigned) or is not a
 * sign-extension of the lower half (signed); SF/ZF/AF/PF left undefined. */


/* Evaluate a flags-based Jcc condition (JCXZ/JECXZ handled separately). */
/* §near-branch-rip — 근거리 분기 타겟을 c->rip 에 커밋한다.
 *
 * 폭은 **유효 오퍼랜드 크기**다(CS.D 는 그 기본값일 뿐, 0x66 이 뒤집는다), 그리고
 * 16비트면 SDM 이 `EIP <- tempEIP AND 0000FFFFH` 라 **상위 16비트를 지운다**.
 * 예전엔 상위를 보존했는데(`(c->rip & ~0xFFFF) | …`), 그러면 어딘가에서 한 번
 * 들어온 쓰레기가 그 세그먼트를 도는 내내 EIP 상위에 남는다 — `920998e5` 의
 * DIBENG 결함이 정확히 그 모양(0xffff | 유효 오프셋)이었다.  «다른 데서 0 으로
 * 유지되니 괜찮다» 는 불변식에 기대지 말고 규칙대로 지운다.
 *
 * is32 = 유효 오퍼랜드 크기가 32비트인가.  ★호출자는 CS.D 가 아니라 opw 를
 * 넘겨야 한다. */
void set_branch_rip(jit_cpu_t *c, BOOLEAN is32, UINT64 target)
{
    c->rip = is32 ? (target & 0xFFFFFFFFu) : (target & 0xFFFFu);
}

/* Stack access at SS:offset, translated through the page tables (identity
 * when paging off).  Returns FALSE on a non-present or page-spanning stack
 * slot — the caller falls back to VM *before* any state mutation, preserving
 * the clean instruction boundary. */

/* §stack-pf — 스택 원소가 «없는 페이지» 에 닿았다: 그 바이트로 #PF 를 «분류» 해 둔다 (xlate_data → g_pgflt).  부르는 쪽이
 *   FALSE 를 내면 블록이 그 명령 앞에서 나가고 jit_deliver_pending 이 JIT 안에서 낸다 — 일반 읽기·쓰기(lmem_get/put)와 같은 길.
 *   전에는 분류 없이 FALSE 만 냈고, 대기 폴트가 없으니 디스패처가 커버리지 bail 로 읽어 HV 로 넘겼다: 실측 2026-10-27 Win98 설치
 *   (install-kor-reboot3, 실 Award — A20 때문에 HV 를 믿을 수 없는 축)에서 Win16 앱 스택이 아래로 자라 아직 안 올라온 페이지에
 *   닿는 ENTER (45f:4e67 · 45f:65a · 1c97:3cfc) 마다 `[jit-gap] enter` 로 HV 에 갔다.  4 MB 큰 페이지(PG_FALLBACK)는 분류가
 *   없으니 예전처럼 FALSE 만 남는다. */
static void stack_pf_classify(jit_cpu_t *c, UINT32 lin, UINT32 w, BOOLEAN is_write)
{
    for (UINT32 i = 0; i < w; i++) {
        UINT32 phys;
        if (!xlate(c, lin + i, 1, &phys)) { (void)xlate_data(c, lin + i, 1, is_write, &phys); return; }
    }
}
BOOLEAN stack_write(jit_cpu_t *c, UINT64 off, UINT32 w, UINT64 val)
{
    /* §ss-limit — the SS limit governs the IMPLICIT stack accesses too, not just
     * explicit SS-relative operands.  This used to compute SS.base + off and
     * translate with NO segment check at all: an out-of-limit PUSH wrote outside
     * the segment and raised nothing, where silicon raises #SS(0) and performs no
     * access.  Measured against the hardware axis by tcpusslu (ring-3 write arm,
     * 2026-08-27): 224/352 cases faulted on silicon, 0/352 on us, expand-up AND
     * expand-down.  The read twin is tcpusslm.  §PRIORITY: the segment check
     * precedes paging, so it goes BEFORE xlate.  The fault is CLASSIFIED here and
     * delivered in-jit at the boundary, exactly as lmem_put does it. */
    { UINT8 lv = seg_access_vec(c, VM_SEG_SS, (UINT32)off, w, TRUE);
      if (lv) { pm_fault(lv, 0); return FALSE; } }
    UINT32 lin = (UINT32)(c->seg[VM_SEG_SS].base + off);
    UINT32 phys;
    if (xlate(c, lin, w, &phys)) {
        /* §ac-stack — 정렬 검사도 «암시적 스택 접근» 에 걸린다.  §ss-limit 과 같은
         * 배치였다: 규칙이 ih_push/ih_pop + jit_helper_push/pop **넷에만** 손으로
         * 있었고(그 넷이 정확히 tcpumemu kind 'S' 폼이 태우던 자리다), 같은 이
         * 함수를 지나는 PUSHA/POPA/LEAVE/RET/far CALL 엔 없었다.  실측으로 확정:
         * 실리콘 대비 여섯 폼 전부 불일치.
         * ★우선순위: #AC 는 #PF 보다 «낮다».  그래서 xlate 성공 뒤에 본다 —
         * 여기 도달했으면 페이지는 있다. */
        if (ac_check(c, lin, w)) return FALSE;
        if (w == 2) mem_write16(phys, (UINT16)val); else mem_write32(phys, (UINT32)val);
        return TRUE;
    }
    /* Spans a page boundary (xlate refuses a single multi-byte translation): write
     * byte-by-byte, translating each byte on its own.  Correct under real-mode
     * identity AND paging (the two pages can map to non-adjacent frames); a
     * not-present second page returns FALSE so the caller falls back and the VM
     * raises the #PF.  A 32-bit PUSH onto a 16-bit stack straddling a 4K boundary
     * (e.g. the TESTCPU prologue's `push edi` at SP=0x225E) hits this. */
    { UINT32 pb[8];
      for (UINT32 i = 0; i < w; i++)                 /* 전부 먼저 변환 = #PF 배제 */
          if (!xlate(c, lin + i, 1, &pb[i])) { stack_pf_classify(c, lin, w, TRUE); return FALSE; }   /* §stack-pf */
      if (ac_check(c, lin, w)) return FALSE;         /* §ac-stack (걸침 ⇒ 비정렬) */
      for (UINT32 i = 0; i < w; i++)
          mem_write8(pb[i], (UINT8)(val >> (i * 8)));
    }
    return TRUE;
}
BOOLEAN stack_read(jit_cpu_t *c, UINT64 off, UINT32 w, UINT64 *out)
{
    /* §ss-limit — see stack_write.  Read twin; measured by tcpusslm (CPL0 read
     * arm, 2026-08-27): 64/176 cases faulted on silicon, 0/176 on us. */
    { UINT8 lv = seg_access_vec(c, VM_SEG_SS, (UINT32)off, w, FALSE);
      if (lv) { pm_fault(lv, 0); return FALSE; } }
    UINT32 lin = (UINT32)(c->seg[VM_SEG_SS].base + off);
    UINT32 phys;
    if (xlate(c, lin, w, &phys)) {
        if (ac_check(c, lin, w)) return FALSE;       /* §ac-stack — stack_write 참조 */
        *out = (w == 2) ? mem_read16(phys) : mem_read32(phys);
        return TRUE;
    }
    /* Spans a page boundary — read byte-by-byte (see stack_write). */
    { UINT32 pb[8]; UINT64 v = 0;
      for (UINT32 i = 0; i < w; i++)
          if (!xlate(c, lin + i, 1, &pb[i])) { stack_pf_classify(c, lin, w, FALSE); return FALSE; }   /* §stack-pf */
      if (ac_check(c, lin, w)) return FALSE;         /* §ac-stack */
      for (UINT32 i = 0; i < w; i++)
          v |= (UINT64)mem_read8(pb[i]) << (i * 8);
      *out = v;
    }
    return TRUE;
}
/* Validate that a `w`-byte stack frame at SS:off is fully accessible without
 * mutating anything — used to pre-clear a multi-slot far frame so the
 * individual pushes/pops can't fail half-way (partial-mutation hazard).
 * A frame straddling a 4K page (xlate's span guard) is probed byte-by-byte,
 * mirroring stack_write/read's split path — the actual accesses split the
 * same way, so the "pre-probed: cannot fail" invariant holds.  Without this
 * every PUSHA/IRET/far-CALL whose frame happens to cross a page boundary
 * needlessly fell back to the VM (real mode included — identity map). */
static BOOLEAN stack_probe_common(jit_cpu_t *c, UINT64 off, UINT32 w, BOOLEAN arm)
{
    /* §ss-limit — the probe MUST run the same segment check the following
     * stack_write will, or the "pre-probed: cannot fail" invariant breaks and a
     * multi-slot frame (PUSHA / far CALL / IRET) half-mutates when slot k lands
     * outside the limit.  is_write=TRUE is the strict side, which is what this
     * function exists for (it pre-clears WRITES); for SS it is also EXACT, since
     * the only arm TRUE adds is the writable-data test and SS can never hold a
     * non-writable segment — every SS load path validates that (pm_check_ss).
     *
     * ★`arm` decides whether the violation is CLASSIFIED (pm_fault) or merely
     * refused.  Classify by default: a bare FALSE becomes STEP_FALLBACK, and
     * under the sweep oracle there IS no VM to fall back to — markverify turns
     * a fallback into a `[jit-gap] FREEZE`, so every limit-violating PUSHA/far
     * frame would hang the oracle instead of faulting
     * ([[feedback_hv_fallback_is_not_an_escape_hatch]]: leave the
     * classification and the dispatcher vectors it in-jit).  The ONE caller
     * that must NOT classify is intr_pm, which probes while BUILDING a fault
     * frame — a stack fault there is #DF territory we do not model, and an
     * armed #SS would be delivered as if it were the original exception. */
    { UINT8 lv = seg_access_vec(c, VM_SEG_SS, (UINT32)off, w, TRUE);
      if (lv) { if (arm) pm_fault(lv, 0); return FALSE; } }
    UINT32 lin = (UINT32)(c->seg[VM_SEG_SS].base + off);
    UINT32 phys;
    /* ★§ac-stack — 여기서 #AC 를 «보지 않는다».  한 번 넣었다가 틀렸다: 이 함수의 w 는
     * 프레임 «전체» 크기(PUSHA 면 16/32)이고 #AC 는 «원소» 정렬(2/4)을 보는 것이라,
     * ac_misaligned(lin, w) 는 16바이트 정렬을 요구하는 과잉 검사가 된다.  실측으로
     * tcpusslu 의 pusha 폼 하나가 그 과잉을 잡아냈다(2026-08-27).
     * 대신 «정렬은 프레임 내내 균일하다» 는 성질을 쓴다 — 슬롯 간격이 원소 폭이고
     * 랩도 그 배수라, #AC 가 날 프레임이면 **첫 슬롯**에서 난다.  그래서 프레임
     * 기록자가 stack_write/stack_read 의 반환값만 존중하면 부분 쓰기가 안 생긴다. */
    if (xlate(c, lin, w, &phys)) return TRUE;
    for (UINT32 i = 0; i < w; i++)                       /* paging miss, or a page-spanning frame */
        if (!xlate(c, lin + i, 1, &phys)) { if (arm) stack_pf_classify(c, lin, w, TRUE); return FALSE; }   /* §stack-pf */
    return TRUE;
}
BOOLEAN stack_probe(jit_cpu_t *c, UINT64 off, UINT32 w)
{ return stack_probe_common(c, off, w, TRUE); }
/* Frame-construction probe: same check, but a segment violation is NOT armed as
 * a pending fault (see stack_probe_common's `arm`).  intr_pm only. */
BOOLEAN stack_probe_quiet(jit_cpu_t *c, UINT64 off, UINT32 w)
{ return stack_probe_common(c, off, w, FALSE); }

/* ★§frame-once — 여러 슬롯 스택 프레임 SS:[off, off+len) 를 «한 번» 짚어 물리 주소 하나를 낸다.
 *   슬롯마다 stack_probe + stack_read/write 를 하면 프레임 하나에 세그먼트 검사와 xlate 가 슬롯 수 × 2 번
 *   돈다 (Win3.1 386 확장: V86 복귀 IRETD 하나가 xlate 18 번 — 실측 2026-10-11, xlate 의 77 % 가 이 자리들).
 *   자격 = 랩 없음(off+len-1 ≤ spmask) · SS 검사 통과 · 원소 정렬(→ #AC 불가) · 한 페이지 · present.
 *   ★슬롯 검사와 같은 답이다: 연속 범위의 한도 검사(위·아래 확장 둘 다)는 슬롯 검사의 논리곱이고, 같은
 *   페이지의 슬롯들은 같은 TLB 항목을 탄다.  ★폴트를 «무장하지 않는다» — FALSE 는 「자격 없음」이고
 *   부르는 쪽은 슬롯 길을 그대로 돌아 거기서 폴트가 분류된다. */
BOOLEAN stack_frame_phys(jit_cpu_t *c, UINT64 off, UINT32 len, UINT32 elem, UINT64 spmask, UINT32 *phys)
{
    if (off + len - 1u > spmask) return FALSE;
    if (seg_access_vec(c, VM_SEG_SS, (UINT32)off, len, TRUE)) return FALSE;
    UINT32 lin = (UINT32)(c->seg[VM_SEG_SS].base + off);
    if (lin & (elem - 1u)) return FALSE;
    return xlate(c, lin, len, phys);
}

/* Real-mode 16-bit stack push/pop (SS:SP).  Used by CALL/RET/RETF; callers
 * gate on a 16-bit stack + operand size, so 32-bit ESP/operand cases fall
 * back to VM rather than being silently mishandled.  Return FALSE (without
 * mutating SP) on an inaccessible stack slot. */
static BOOLEAN rm_push16(jit_cpu_t *c, UINT16 val)
{
    UINT64 sp = (c->gpr[4] - 2) & 0xFFFFu;
    if (!stack_write(c, sp, 2, val)) return FALSE;
    c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | sp;
    return TRUE;
}

/* ★32 비트 피연산자 폼의 리얼/V86 push — Bochs `push_32` 가 리얼 팔에서 하는 그것
 *   (SS 가 16 비트라 SP 로 접는다; 32 비트 SS 는 부르는 쪽이 거른다). */
static BOOLEAN rm_push32(jit_cpu_t *c, UINT32 val)
{
    UINT64 sp = (c->gpr[4] - 4) & 0xFFFFu;
    if (!stack_write(c, sp, 4, val)) return FALSE;
    c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | sp;
    return TRUE;
}

static BOOLEAN rm_pop16(jit_cpu_t *c, UINT16 *out)
{
    UINT64 sp = c->gpr[4] & 0xFFFFu;
    UINT64 v;
    if (!stack_read(c, sp, 2, &v)) return FALSE;
    *out = (UINT16)v;
    c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | ((sp + 2) & 0xFFFFu);
    return TRUE;
}

/* (step_res_t is defined up by the decode-cache entry, so the entry can hold a
 * compiled-handler function pointer.) */

/* ===== Compiled handlers (§5 Phase B) ==================================== *
 * One dedicated function per migrated mnemonic, executing straight from the
 * cache entry's lowered operands — no bulky Zydis copy, no mnemonic switch, no
 * operand-type re-parse.  Each MUST be byte-identical to its slow-path case;
 * they reuse the same do_ and lop_ primitives so semantics can't drift.  An
 * operand the compiled form can't handle (lop_read/write returns FALSE) yields
 * STEP_FALLBACK exactly like the slow path.  jit_scalar_entry() assigns one only
 * when every visible operand is cleanly lowered, so the fast path is never
 * entered for a case it couldn't reproduce. */

/* MOV r/m, r/m/imm — no flags.  Read source then write dest (dest feasibility is
 * proven by the write's own check, so a fallback leaves no partial effect). */

/* §cont-fault — cont 로 emit 된 핸들러(jit_emit_handler_cont)는 ilen==0 으로 불리고
 * c->rip 이 블록 ENTRY 에 머문다(누적 RIP 모델: 디스패처가 블록 끝에 cum[done] 을
 * 한 번만 더한다).  그래서 여기서 fault 를 «직접» 벡터링하면 push 되는 return
 * address 가 이 명령이 아니라 블록 첫 명령이 된다.
 *
 * ★그렇다고 HV 폴백으로 강등하면 안 된다.  STEP_FALLBACK 은 원래 «하이퍼바이저가
 * 이 명령을 실행해야 한다» 는 뜻이고 HV 전환은 이 판에서 가장 비싼 사건이다 —
 * 그렇게 강등했더니 V86 PUSHF 의 #GP 가 통째로 [jit-gap] 이 됐다(2026-08-26,
 * 내가 낸 회귀).  같은 모양의 사고가 g_jit_side_exit 주석에 이미 기록돼 있다
 * (Win95 설치에서 bail 마다 VM 으로 튕겨 게스트가 SUWIN UAE 로 죽었다).
 *
 * 대신 **분류를 남긴 채**(g_pmflt_set / g_pgflt_set 를 지우지 않고) STEP_FALLBACK 을
 * 돌린다.  jit_run_one 이 bail 뒤에 하는 일이 정확히 우리가 원하는 것이다:
 *   1. branch_end 가 FALSE 이므로 jit_advance_rip(c, cum[done]) 로 c->rip 을
 *      **이 명령**에 맞춘다 (핸들러가 rip 을 알 필요조차 없다).
 *   2. g_pgflt_set/g_pmflt_set 이 서 있으면 jit_deliver_pending() 이 in-jit 로
 *      벡터링하고 STEP_OK 를 낸다 — VM 왕복도 [jit-gap] 도 없다.
 * mem/stack 헬퍼가 faulting 할 때 이미 쓰던 바로 그 경로다.
 *
 * ilen!=0(term/보통 경로)에서는 아무 일도 안 한다 — 거기서는 sync-in 된 rip 으로
 * 직접 전달하는 편이 한 단계 짧다. */
#define CONT_FAULT_DEFER(ILEN) do { if (!(ILEN)) return STEP_FALLBACK; } while (0)



/* Two-operand ALU — decode-time split into one handler per mnemonic (the slow
 * path's per-hit mnemonic switch is resolved once, at jit_scalar_entry).  Each op
 * also gets a reg/reg fast variant (ih_*_rr) that reads/writes GPRs directly via
 * lreg_* — no lop_read kind-switch, no EA, no failure path (GPR access can't
 * fault) — which jit_scalar_entry picks when both operands are GPRs.  All mirror
 * the slow ALU case: read ops[0] then op1 (EA validation before any mutation),
 * shared do_* for identical flags, writeback unless CMP/TEST. */



/* Far RET (RETF) [imm16] — pop IP:CS off a 16-bit stack, load CS.  Real-mode /
 * V86 + 16-bit stack/operand only (PM RETF = descriptor/privilege → slow path).
 * Mirrors the far branch of the RET case. */
/* ★§pacer §5.2 — far 이동·IRET 의 사건 비용.  네 입구(ih_callf · ih_jmpf · ih_retf · do_iret)를 감싸 «성공(STEP_OK) 의 전후»
 *   로 가른다: 리얼/V86 은 RM 값, 보호 모드는 링이 바뀌었나(CPL)·게이트를 지났나(`g_far_gate`)로.  폴백(VM)은 HV 축의 비용이라
 *   안 낸다.  (안에서 폴트가 전달됐으면 그 전달 비용이 따로 붙는다 — 이동 값은 근사로 남긴다.) */
static UINT8 g_far_gate;
static BOOLEAN far_rm(const jit_cpu_t *c) { return (BOOLEAN)(!(c->cr0 & 1u) || (c->rflags & RFLAGS_VM)); }
static step_res_t ih_retf_(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, BOOLEAN has_adj, UINT16 adj);
step_res_t ih_retf(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, BOOLEAN has_adj, UINT16 adj)
{
    BOOLEAN rm = far_rm(c); UINT8 cpl0 = c->cpl;
    step_res_t r = ih_retf_(c, ilen, mode, opw, has_adj, adj);
    if (r == STEP_OK)
        jit_pace_ev(c, rm ? CPU_EV_RETF_RM : (c->cpl > cpl0 ? CPU_EV_RETF_PM_OUTER : CPU_EV_RETF_PM), 1);
    return r;
}
static step_res_t ih_retf_(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, BOOLEAN has_adj, UINT16 adj)
{
    (void)ilen;
    if (!seg_is_realmode_style(c)) {
        /* PM same-privilege far RET (the pair of the PM far CALL): peek (E)IP:CS
         * off the 16-bit stack, check+walk the return code segment (pm_check_cs =
         * Bochs return_protected's check_cs with check_rpl=0, check_cpl=RPL;
         * #GP/#NP delivered in-jit, SP untouched), and on RPL==CPL load
         * CS:(E)IP and adjust SP.  Operand size selects the frame element width
         * (16: IP+CS words / 32: EIP+CS dwords, CS = low word — Bochs
         * return_protected os32L); stack size comes from SS.D (SP vs ESP —
         * Bochs temp_RSP selection).  Return to outer privilege (RPL>CPL,
         * pops SS:SP) falls back. */
        UINT32 w = (opw == 4) ? 4u : 2u;           /* frame element width */
        BOOLEAN ssz32 = vm_seg_is_32bit(c->seg[VM_SEG_SS]);
        UINT64  spmask = ssz32 ? 0xFFFFFFFFull : 0xFFFFull;
        UINT64  sp = (ssz32 ? c->gpr[4] : (c->gpr[4] & 0xFFFFull)) & spmask;
        if (!stack_probe(c, sp, w) ||
            !stack_probe(c, (sp + w) & spmask, w)) return STEP_FALLBACK;  /* (E)IP + CS */
        UINT64 pip, pcs;
        stack_read(c, sp,                w, &pip);
        stack_read(c, (sp + w) & spmask, w, &pcs);
        UINT32 newip = (UINT32)pip;
        UINT16 newcs = (UINT16)pcs;
        UINT8 cpl = c->cpl;                        /* tracked CPL, not CS.RPL (fake-CPL sweep) */
        UINT8 rpl = newcs & 3u;
        if ((newcs & 0xFFFCu) == 0) {              /* null → #GP(0) */
            pm_fault(13, 0);
            return pm_deliver_fault(c->hv, c);
        }
        if (rpl < cpl) {                           /* RET to more privilege → #GP(sel).
                                                    * Checked BEFORE pm_check_cs so a
                                                    * passing descriptor's A-bit touch
                                                    * can't precede the fault. */
            pm_fault(13, (UINT16)(newcs & 0xFFFCu));
            return pm_deliver_fault(c->hv, c);
        }
        vm_seg_t ncs; UINT8 tdpl;
        pmseg_res_t r = pm_check_cs(c, newcs, /*check_rpl=*/0, /*check_cpl=*/rpl, &ncs, &tdpl);
        if (r == PMSEG_FAULT)  return pm_deliver_fault(c->hv, c);
        if (r != PMSEG_OK)     return STEP_FALLBACK;            /* gate/TSS/paged → VM */
        if (newip > ncs.limit) {                   /* branch_far: (E)IP > limit → #GP(0) */
            pm_fault(13, 0);
            return pm_deliver_fault(c->hv, c);
        }
        UINT32 imm = has_adj ? (UINT32)adj : 0u;
        if (rpl == cpl) {                          /* RETURN TO SAME LEVEL */
            UINT64 newsp = sp + 2u * w + imm;
            c->gpr[4] = ssz32 ? (newsp & 0xFFFFFFFFull)
                              : ((c->gpr[4] & ~0xFFFFull) | (newsp & 0xFFFFull));
            ncs.selector = newcs;                   /* RPL = rpl = CPL (unchanged) */
            c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
            c->rip = newip;
            return STEP_OK;
        }
        /* RETURN TO OUTER PRIVILEGE (rpl > cpl): the frame is IP, CS, [imm
         * param bytes], (E)SP, SS (Bochs return_protected outer path) — pop the
         * new stack, switch down to the less-privileged ring, and null any
         * DS/ES/FS/GS whose DPL < the new CPL. */
        UINT64 spoff = sp + 2u * w + imm, ssoff = sp + 3u * w + imm;
        if (!stack_probe(c, spoff & spmask, w) ||
            !stack_probe(c, ssoff & spmask, w)) return STEP_FALLBACK;
        UINT64 newsp, newss;
        stack_read(c, spoff & spmask, w, &newsp);
        stack_read(c, ssoff & spmask, w, &newss);
        if (((UINT16)newss & 0xFFFCu) == 0)  return STEP_FALLBACK;   /* null SS → #GP */
        if (((UINT16)newss & 3u) != rpl)     return STEP_FALLBACK;   /* SS.rpl == CS.rpl */
        vm_seg_t nss;
        if (pm_seg_walk_data(c, (UINT16)newss, &nss, /*cpl=*/rpl) != PMSEG_OK) return STEP_FALLBACK;
        if (((nss.attrib >> 5) & 3u) != rpl) return STEP_FALLBACK;   /* SS.dpl == CS.rpl */
        /* commit — no fault past here */
        ncs.selector = newcs;                       /* RPL = rpl = new CPL */
        c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
        c->cpl = (UINT8)rpl;
        c->rip = newip;
        nss.selector = (UINT16)newss;
        BOOLEAN nss32 = vm_seg_is_32bit(nss);
        c->seg[VM_SEG_SS] = nss; jit_segfb_one(c, VM_SEG_SS);
        /* ★imm is released TWICE, and the second one is on the OUTER stack.
         * The first (in spoff/ssoff above) steps over the parameters the gate
         * copied onto the inner stack; this one drops the caller's own copy,
         * which is still sitting on the stack being returned to.  SDM RET
         * "RETURN-TO-OUTER-PRIVILEGE-LEVEL": ESP <- ESP + SRC after SS:ESP is
         * loaded; Bochs return_protected does `SP = return_RSP + pop_bytes`
         * (ret_far.cc:245).  Without it every inter-ring `retf imm` leaves the
         * caller imm bytes short — and the next `pop` reads an argument slot
         * instead of what it saved.  (Measured 2026-08-13: a Win95 SDM helper
         * called through a ring-0 thunk with `retf 4` came back with SP 4 low,
         * so its `pop si` restored the pushed I/O base 0x1F0 into SI and the
         * IDE candidate-table walk read garbage from SS:0x1F0.) */
        UINT64 outsp = newsp + imm;
        c->gpr[4] = nss32 ? (outsp & 0xFFFFFFFFull)
                          : ((c->gpr[4] & ~0xFFFFull) | (outsp & 0xFFFFull));
        for (int s = VM_SEG_ES; s <= VM_SEG_GS; s++) {
            if (s == VM_SEG_CS || s == VM_SEG_SS) continue;
            UINT16 ar = c->seg[s].attrib;
            if ((ar & 0x80u) == 0) continue;                        /* already unusable */
            BOOLEAN cc = (ar & 0x08u) && (ar & 0x04u);              /* conforming code */
            if (!cc && (((ar >> 5) & 3u) < rpl)) { c->seg[s].selector = 0; c->seg[s].attrib = 0; jit_segfb_one(c, s); }   /* §null-clr 아님 — IRET 무효화와 같은 규칙으로 둠 (RETF 는 따로 안 쟀다 · jit_engine.h) */
        }
        return STEP_OK;
    }
    if (vm_seg_is_32bit(c->seg[VM_SEG_SS])) return STEP_FALLBACK;
    if (opw == 4) {
        /* Real/V86 32-bit operand far RET (Bochs RETfar32_Iw real-mode path):
         * EIP = pop32, CS = pop32 low word (MSW discarded), EIP checked against
         * the CURRENT CS limit (#GP(0) — rare edge, VM raises it natively),
         * full 32-bit EIP loaded. */
        UINT16 sp32 = (UINT16)(c->gpr[4] & 0xFFFFu);
        if (!stack_probe(c, sp32, 8))          return STEP_FALLBACK;
        UINT64 pip32, pcs32;
        stack_read(c, sp32,                 4, &pip32);
        stack_read(c, (UINT16)(sp32 + 4),   4, &pcs32);
        if ((UINT32)pip32 > c->seg[VM_SEG_CS].limit) return STEP_FALLBACK;  /* #GP(0) → VM */
        UINT16 nsp32 = (UINT16)(sp32 + 8);
        if (has_adj) nsp32 = (UINT16)(nsp32 + adj);
        c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | nsp32;
        load_seg_realmode(c, VM_SEG_CS, (UINT16)pcs32);
        c->rip = (UINT32)pip32;
        return STEP_OK;
    }
    UINT16 sp = (UINT16)(c->gpr[4] & 0xFFFFu);
    if (!stack_probe(c, sp, 4))                return STEP_FALLBACK;
    UINT16 newip = 0, newcs = 0;   /* always written below (stack_probe(4) passed) */
    rm_pop16(c, &newip);
    rm_pop16(c, &newcs);
    if (has_adj)
        c->gpr[4] = (c->gpr[4] & ~0xFFFFull)
                  | (((c->gpr[4] & 0xFFFFu) + adj) & 0xFFFFu);
    load_seg_realmode(c, VM_SEG_CS, newcs);
    /* §near-branch-rip — 이 가지는 16비트 프레임(rm_pop16)이라 폭이 2 로 고정이다.
     * 32비트 오퍼랜드 far RET 은 위쪽 opw==4 가지가 `c->rip = pip32` 로 처리한다. */
    set_branch_rip(c, FALSE, newip);
    return STEP_OK;
}

/* ---- far-CALL fallback diagnosis --------------------------------------- *
 * Which ih_callf / callf_via_gate branch bailed to the VM, + the resolved target
 * selector and (for the gate path) its descriptor type.  Printed by run.c's gap
 * log so a PM far-CALL gap names its exact cause instead of a bare "op=ff ... ->
 * VM" — the far-CALL twin of the g_intr_pm_reason instrument (kept as durable
 * gap-triage infra, like it). */
int    g_callf_reason = 0;
UINT16 g_callf_newcs  = 0;   /* resolved target selector (if the read succeeded) */
UINT8  g_callf_gtype  = 0;   /* gate/TSS descriptor type (if reached callf_via_gate) */
const char *const g_callf_name[] = {
    "OK", "op_kind", "indirect_ea", "samepriv_stack_probe",
    "gate_desc_paged", "gate_TSS_or_TASKGATE", "gate_NP", "gate_priv",
    "gate_null_target", "gate_cs_walk", "gate_cs_lesspriv", "gate_off_limit",
    "gate_ring_nonzero", "gate_tss_stack", "gate_ss_walk", "gate_ss_dpl",
    "gate_ss_rpl", "gate_param_paged", "gate_slot_paged", "gate_samepriv_probe",
};
enum {
    CALLF_OK = 0, CALLF_OP_KIND, CALLF_IND_EA, CALLF_SAMEPRIV_STACK_PROBE,
    CALLF_GATE_DESC_PAGED, CALLF_GATE_TSS_TASKGATE, CALLF_GATE_NP, CALLF_GATE_PRIV,
    CALLF_GATE_NULL_TGT, CALLF_GATE_CS_WALK, CALLF_GATE_CS_LESSPRIV, CALLF_GATE_OFF_LIMIT,
    CALLF_GATE_RING_NONZERO, CALLF_GATE_TSS_STACK, CALLF_GATE_SS_WALK, CALLF_GATE_SS_DPL,
    CALLF_GATE_SS_RPL, CALLF_GATE_PARAM_PAGED, CALLF_GATE_SLOT_PAGED, CALLF_GATE_SAMEPRIV_PROBE,
};
static step_res_t callf_bail(int reason) { g_callf_reason = reason; return STEP_FALLBACK; }

/* ═══════════════════════════════════════════════════════════════════════════
 * §tss-switch — 하드웨어 태스크 스위치.  정본 = Bochs cpu/tasking.cc `task_switch`
 * (86Box x86seg.c `taskswitch286` 대조 — 순서만 다르고 효과는 같다; 86Box 가 JMP 뒤
 * NT 를 지우고 옛 TSS 에 CR3 를 되쓰는 두 가지는 SDM 표(«JMP: new NT 변화 없음» ·
 * CR3 는 정적 필드)와 Bochs 를 따른다).
 *
 * 왜 여기인가: PM 의 `jmp/call far` 가 TSS·태스크 게이트를 만나면, IRET 이 NT=1 이면,
 * 인터럽트 IDT 항목이 태스크 게이트면 «전부 VM 폴백» 이었다 — 미구현이 낸 갭이다.
 * CWSDPMI 는 클라이언트↔호스트 링 전환마다 `jmp 60:0`/`70:0` 를 쓰므로 Quake 가
 * 25 s 에 3300 번 갭으로 나갔다(2026-09-22).  네 입구(`ih_jmpf` · `callf_via_gate` ·
 * `do_iret` · `jit_deliver_intr_pm`)가 이 한 함수를 부른다.
 *
 * 규약:
 *   · «커밋 전» 에는 아무것도 안 바꾼다 — 그 사이의 #TS/#GP/#NP 는 pm_fault 로 분류해
 *     현재 문맥에서 전달하고, 페이지가 없는 등 «못 모델링» 은 STEP_FALLBACK(VM 이
 *     같은 명령을 다시 하고 폴트를 낸다).  그래서 새 TSS 는 먼저 «전부 읽어 두고»,
 *     쓰는 자리는 먼저 «전부 짚어 본 뒤» 쓴다.
 *   · «커밋 뒤»(TR 적재부터) 의 #TS/#NP/#SS/#GP 는 새 태스크 문맥에서 전달한다
 *     (Bochs 「exception after commit point」).  거기서 전달까지 실패하면 되돌릴 길이
 *     없다 — 로그를 남기고 새 태스크 첫 명령으로 간다 (폴백은 옛 rip 을 되살려 더 나쁘다).
 *   · TSS 접근은 «시스템 접근» 이다: U/S 를 안 본다 (Bochs system_read/write) —
 *     xlate_data 는 c->cpl 로 U/S 를 재므로 못 쓰고 xlate(present 만) 로 짚는다.
 *   · CR3 적재는 값이 같아도 TLB 를 비운다 (SDM 4.10.4.1 「task switch invalidates
 *     TLB」 · 86Box flushmmucache 무조건).
 * ═══════════════════════════════════════════════════════════════════════════ */
enum { TSW_JMP = 0, TSW_CALL, TSW_IRET, TSW_INT };
static BOOLEAN cr_store(jit_cpu_t *c, UINT8 slot, UINT32 v32);   /* 아래 — CR 쓰기 규칙 한 벌 */

/* 시스템 접근 — 선형 주소, U/S 무시, 페이지 걸침 허용.  FALSE = 페이지 없음. */
BOOLEAN sys_rd(jit_cpu_t *c, UINT32 lin, UINT32 w, UINT32 *out)
{
    UINT32 phys;
    if (g_dview.n) {                                                 /* §dview */
        const UINT8 *h = dview_find(lin, w);
        if (h) { UINT32 v = 0; __builtin_memcpy(&v, h, w); *out = v; return TRUE; }
    }
    if (((lin & 0xFFFu) + w) <= 0x1000u) {
        if (!xlate(c, lin, w, &phys)) return FALSE;
        dview_note(lin, phys);                                       /* §dview */
        *out = (w == 4u) ? mem_read32(phys) : (w == 2u) ? mem_read16(phys) : mem_read8(phys);
        return TRUE;
    }
    UINT32 v = 0;
    for (UINT32 i = 0; i < w; i++) {
        if (!xlate(c, lin + i, 1, &phys)) return FALSE;
        v |= (UINT32)mem_read8(phys) << (8u * i);
    }
    *out = v; return TRUE;
}
BOOLEAN sys_wr(jit_cpu_t *c, UINT32 lin, UINT32 w, UINT32 val)
{
    UINT32 phys;
    if (((lin & 0xFFFu) + w) <= 0x1000u) {
        if (!xlate(c, lin, w, &phys)) return FALSE;
        if (w == 4u) mem_write32(phys, val); else if (w == 2u) mem_write16(phys, (UINT16)val); else mem_write8(phys, (UINT8)val);
        return TRUE;
    }
    for (UINT32 i = 0; i < w; i++) {
        if (!xlate(c, lin + i, 1, &phys)) return FALSE;
        mem_write8(phys, (UINT8)(val >> (8u * i)));
    }
    return TRUE;
}
/* §tss-batch — 시스템 구간 [lin, lin+len) 이 한 페이지 안 · RAM 이면 그 호스트 포인터 (변환 한 번 — `sys_rd/wr` 가 접근마다 하던
 *   `xlate` 와 같은 항목 · 같은 A).  쓰는 쪽은 다 쓴 뒤 `sys_wr_done` 으로 범위 알림을 한 번 낸다 (`mem_write*` 가 접근마다 내던 것).
 *   아니면 NULL — 호출자가 접근마다의 길로 간다. */
static UINT8 *sys_host(jit_cpu_t *c, UINT32 lin, UINT32 len, UINT32 *gpa)
{
    UINT32 phys;
    if ((lin & 0xFFFu) + len > 0x1000u || !xlate(c, lin, 1, &phys) || !gpa_in_ram(phys, len)) return NULL;
    *gpa = phys;
    return guest_pages[phys >> 12] + (phys & 0xFFFu);
}
static inline void sys_wr_done(UINT32 gpa, UINT32 len) { vgatr_note_write(gpa, len); dc_note_write(gpa, len); pwatch_note(gpa, len, 0, "TSS 일괄 (값 생략)"); }
static inline void hw32(UINT8 *p, UINT32 v) { __builtin_memcpy(p, &v, 4); }
static inline void hw16(UINT8 *p, UINT16 v) { __builtin_memcpy(p, &v, 2); }
static inline UINT32 hr32(const UINT8 *p) { UINT32 v; __builtin_memcpy(&v, p, 4); return v; }
static inline UINT16 hr16(const UINT8 *p) { UINT16 v; __builtin_memcpy(&v, p, 2); return v; }
/* [lin, lin+len) 의 모든 페이지가 present 인가 (쓰기 전 «전부 짚기»). */
BOOLEAN sys_probe(jit_cpu_t *c, UINT32 lin, UINT32 len)
{
    UINT32 phys;
    for (UINT32 a = lin & ~0xFFFu; a < lin + len; a += 0x1000u)
        if (!xlate(c, a < lin ? lin : a, 1, &phys)) return FALSE;
    return TRUE;
}
/* 디스크립터 8 바이트 → vm_seg_t (hidden cache 포맷은 pm_seg_walk_* 와 같다). */
static void desc_to_seg(const UINT8 d[8], UINT16 sel, vm_seg_t *out)
{
    UINT8  access = d[5], flags = d[6];
    UINT32 base  = (UINT32)d[2] | ((UINT32)d[3] << 8) | ((UINT32)d[4] << 16) | ((UINT32)d[7] << 24);
    UINT32 limit = (UINT32)d[0] | ((UINT32)d[1] << 8) | (((UINT32)flags & 0x0Fu) << 16);
    if (flags & 0x80u) limit = (limit << 12) | 0xFFFu;
    out->selector = sel; out->base = base; out->limit = limit;
    out->attrib   = (UINT16)access | (UINT16)((UINT32)(flags >> 4) << seg_attrib_flag_shift());
}
/* GDT/LDT 걷기 (한도 검사 포함) — FALSE = 한도 밖(*lim_bad=TRUE) 또는 페이지 없음(*lim_bad=FALSE · *dlin 유효). */
static BOOLEAN tss_fetch_desc(jit_cpu_t *c, UINT16 sel, UINT8 d[8], UINT32 *dlin, BOOLEAN *lim_bad)
{
    BOOLEAN ti = (sel >> 2) & 1u;
    UINT64 tb = ti ? c->ldtr.base : c->gdtr.base;
    UINT32 tl = ti ? c->ldtr.limit : c->gdtr.limit;
    *lim_bad = FALSE;
    if (ti && (c->ldtr.attrib & 0x80u) == 0) { *lim_bad = TRUE; return FALSE; }
    UINT32 off = sel & 0xFFF8u;
    if ((UINT64)off + 7u > (UINT64)tl) { *lim_bad = TRUE; return FALSE; }
    *dlin = (UINT32)(tb + off);
    return read_desc8(c, *dlin, d);
}
/* 커밋 뒤 폴트 — 새 문맥에서 전달.  전달까지 실패하면 되돌릴 길이 없다 (머리말). */
static step_res_t tss_post_fault(jit_cpu_t *c, UINT8 vec, UINT16 err)
{
    pm_fault(vec, err);
    step_res_t r = pm_deliver_fault(c->hv, c);
    if (r != STEP_OK) {
        serial_printf("[tss-switch] post-commit #%d(err=%x) 전달 실패 — 새 태스크 %04x:%08x 로 계속\n",
                      (UINT64)vec, (UINT64)err, (UINT64)c->seg[VM_SEG_CS].selector, (UINT64)c->rip);
        return STEP_OK;
    }
    return STEP_OK;
}
/* 커밋 뒤 서술자 읽기 실패 — 한도 밖이면 #TS(sel) · 페이지 없음이면 #PF (CR2 = 빠진 선형).
 *   세 오라클이 같다: Bochs fetch_raw_descriptor2 는 한도만 FALSE 로 돌려주고 읽기는
 *   system_read_qword 의 #PF · 86Box readmemw(0, …) 의 #PF · QEMU cpu_ldl_kernel_ra 의 #PF. */
static step_res_t tss_post_desc_fault(jit_cpu_t *c, UINT16 sel, UINT32 dlin, BOOLEAN lim_bad)
{
    if (lim_bad) return tss_post_fault(c, 10, (UINT16)(sel & 0xFFFCu));
    pg_fault_sys_read(c, dlin);
    if (pg_deliver_fault(c->hv, c) != STEP_OK)
        serial_printf("[tss-switch] post-commit #14(sel=%x) 전달 실패 — 새 태스크 %04x:%08x 로 계속\n",
                      (UINT64)sel, (UINT64)c->seg[VM_SEG_CS].selector, (UINT64)c->rip);
    return STEP_OK;
}
/* 커밋 뒤 세그먼트 적재 (Bochs task_switch_load_selector) — DS/ES/FS/GS.
 * null 은 합법(unusable) · 데이터거나 읽기 가능한 코드 · 데이터/비순응이면 RPL·CS.RPL ≤ DPL
 * (#TS) · P=0 → #NP.  A 비트 touch. */
static step_res_t tss_load_data_seg(jit_cpu_t *c, int s, UINT16 sel, UINT8 cs_rpl, BOOLEAN *faulted)
{
    *faulted = FALSE;
    c->seg[s].selector = sel;
    if ((sel & 0xFFFCu) == 0) { c->seg[s].attrib = 0; c->seg[s].base = 0; c->seg[s].limit = 0; return STEP_OK; }   /* null: HV 축과 같이 base/limit 0 */
    UINT8 d[8]; UINT32 dlin; BOOLEAN lb;
    if (!tss_fetch_desc(c, sel, d, &dlin, &lb)) { *faulted = TRUE; return tss_post_desc_fault(c, sel, dlin, lb); }
    UINT8 acc = d[5], type = acc & 0x0Fu;
    if ((acc & 0x10u) == 0 || ((type & 0x8u) && (type & 0x2u) == 0)) { *faulted = TRUE; return tss_post_fault(c, 10, (UINT16)(sel & 0xFFFCu)); }
    if ((type & 0x8u) == 0 || (type & 0x4u) == 0) {              /* data or non-conforming code */
        UINT8 dpl = (acc >> 5) & 3u;
        if ((sel & 3u) > dpl || cs_rpl > dpl) { *faulted = TRUE; return tss_post_fault(c, 10, (UINT16)(sel & 0xFFFCu)); }
    }
    if ((acc & 0x80u) == 0) { *faulted = TRUE; return tss_post_fault(c, 11, (UINT16)(sel & 0xFFFCu)); }
    if ((acc & 0x01u) == 0) { d[5] = acc | 0x01u; write_desc_byte(c, dlin, 5u, d[5]); }
    desc_to_seg(d, sel, &c->seg[s]); jit_segfb_one(c, s);
    return STEP_OK;
}

/* 태스크 스위치 본체.  `sel` = 새 TSS 셀렉터(GDT), `d` = 그 디스크립터 8 바이트 (호출자가
 * 이미 «TSS 타입·P» 를 확인했다 — 입구마다 다른 앞선 검사는 호출자 몫, Bochs STEP 1).
 * `push_err` 면 새 스택에 `errcode` 를 민다 (INT 원천의 오류 코드 예외). */
/* `ret_eip` = 옛 TSS 에 저장할 EIP.  ★핸들러의 `c->rip` 은 «명령 시작» 이다(`ih_callf` 가
 * 복귀 주소를 rip+ilen 으로 만드는 것과 같다) — Bochs 의 EIP 는 이미 다음 명령이라,
 * JMP/CALL/IRET 은 rip+ilen 을, INT 전달은 (프레임에 밀 주소가 이미 c->rip 이므로) c->rip 을
 * 넘긴다.  명령 자신의 주소를 저장하면 되돌아올 때 `jmp tss` 를 다시 실행해 영원히
 * 핑퐁한다 (2026-09-22 첫 판이 그렇게 걸렸다). */
static step_res_t tss_switch_(jit_cpu_t *c, UINT16 sel, const UINT8 d[8], int source,
                              UINT32 ret_eip, BOOLEAN push_err, UINT32 errcode);
step_res_t tss_switch(jit_cpu_t *c, UINT16 sel, const UINT8 d[8], int source,
                      UINT32 ret_eip, BOOLEAN push_err, UINT32 errcode)
{
    dview_close();                                                   /* §dview — 바깥(전달)이 연 창은 옛 CR3 의 것이다 */
    step_res_t r = tss_switch_(c, sel, d, source, ret_eip, push_err, errcode);
    dview_close();
    return r;
}
static step_res_t tss_switch_(jit_cpu_t *c, UINT16 sel, const UINT8 d[8], int source,
                      UINT32 ret_eip, BOOLEAN push_err, UINT32 errcode)
{
    UINT8   ntype = d[5] & 0x0Fu;
    BOOLEAN n32   = ntype >= 9u;                       /* 9/B = 386 TSS, 1/3 = 286 TSS */
    vm_seg_t ntss; desc_to_seg(d, sel, &ntss);
    UINT32  nbase = (UINT32)ntss.base, nlimit = ntss.limit;
    UINT32  nmax  = n32 ? 0x67u : 0x2Bu;
    /* STEP 2: 새 TSS 한도 */
    if (nlimit < nmax) { pm_fault(10, (UINT16)(sel & 0xFFFCu)); return pm_deliver_fault(c->hv, c); }
    /* 옛 TSS */
    UINT8   otype = (UINT8)(c->tr.attrib & 0x0Fu);
    BOOLEAN o32   = otype >= 9u;
    UINT32  obase = (UINT32)c->tr.base, olimit = c->tr.limit;
    UINT32  omax  = o32 ? 0x5Fu : 0x29u;
    if (olimit < omax) { pm_fault(10, (UINT16)(c->tr.selector & 0xFFFCu)); return pm_deliver_fault(c->hv, c); }

    /* ── 짚기 (커밋 전 — 실패는 폴백): 새 TSS 읽기 범위 · 쓸 자리 전부 ────────────
     * ★읽기는 «옛 상태를 저장한 뒤» 한다 (Bochs STEP 5→6 · KVM save→load 순서).  먼저 읽어
     *   두면 obase == nbase(자기 TSS 로의 스위치 — busy 를 손으로 지운 게스트가 낸다)에서
     *   저장 «전» 의 낡은 이미지를 적재한다 (tcputss jmp_busy 로 물렸다, 2026-09-22). */
    UINT32 odesc = (UINT32)(c->gdtr.base + (c->tr.selector & 0xFFF8u));   /* 옛 TSS 디스크립터 */
    UINT32 ndesc = (UINT32)(c->gdtr.base + (sel & 0xFFF8u));               /* 새 TSS 디스크립터 */
    if (!sys_probe(c, nbase, nmax + 1u)) return STEP_FALLBACK;
    if (o32) { if (!sys_probe(c, obase + 0x20, 0x5E - 0x20)) return STEP_FALLBACK; }
    else     { if (!sys_probe(c, obase + 14, 42 - 14))        return STEP_FALLBACK; }
    if ((source == TSW_JMP || source == TSW_IRET) && !sys_probe(c, odesc + 5, 1)) return STEP_FALLBACK;
    if (source != TSW_IRET && !sys_probe(c, ndesc + 5, 1)) return STEP_FALLBACK;
    if ((source == TSW_CALL || source == TSW_INT) && !sys_probe(c, nbase, 2)) return STEP_FALLBACK;

    /* ── STEP 3~5: 옛 busy · 옛 상태 저장 ─────────────────────────────────────── */
    if (source == TSW_JMP || source == TSW_IRET) {           /* 옛 busy 지우기 */
        UINT32 b; sys_rd(c, odesc + 5, 1, &b); sys_wr(c, odesc + 5, 1, b & ~0x02u);
    }
    UINT32 oEFL = (UINT32)c->rflags;
    if (ntype == 0x3u || ntype == 0xBu) oEFL &= ~(1u << 14);  /* 새 TSS 가 busy(IRET 복귀) → 옛 NT 지움 */
    /* ★RF: 폴트 전달은 fault_deliver_rf 가 live RF 를 세운 채 여기 온다.  스택 프레임 이미지에는
     *   RF 가 실리지만(실기 AMD 로 확인) TSS 이미지에는 — Bochs 만 세우고 **86Box(정본)·KVM(HV 축)·
     *   QEMU 는 안 세운다** (tcputss gp_tgate 의 aefl 로 갈렸다, 2026-09-22).  정본을 따른다. */
    if (source == TSW_INT) oEFL &= ~(1u << 16);
    UINT32 og_; UINT8 *op_ = o32 ? sys_host(c, obase + 0x20, 0x5E - 0x20, &og_) : NULL;   /* §tss-batch */
    if (op_) {
        hw32(op_ + 0x00, ret_eip); hw32(op_ + 0x04, oEFL);
        for (UINT32 i = 0; i < 8; i++) hw32(op_ + 0x08 + 4u*i, (UINT32)c->gpr[i]);
        hw16(op_ + 0x28, c->seg[VM_SEG_ES].selector); hw16(op_ + 0x2C, c->seg[VM_SEG_CS].selector);
        hw16(op_ + 0x30, c->seg[VM_SEG_SS].selector); hw16(op_ + 0x34, c->seg[VM_SEG_DS].selector);
        hw16(op_ + 0x38, c->seg[VM_SEG_FS].selector); hw16(op_ + 0x3C, c->seg[VM_SEG_GS].selector);
        sys_wr_done(og_, 0x5E - 0x20);
    } else if (o32) {
        sys_wr(c, obase + 0x20, 4, ret_eip); sys_wr(c, obase + 0x24, 4, oEFL);
        for (UINT32 i = 0; i < 8; i++) sys_wr(c, obase + 0x28 + 4u*i, 4, (UINT32)c->gpr[i]);
        sys_wr(c, obase + 0x48, 2, c->seg[VM_SEG_ES].selector); sys_wr(c, obase + 0x4C, 2, c->seg[VM_SEG_CS].selector);
        sys_wr(c, obase + 0x50, 2, c->seg[VM_SEG_SS].selector); sys_wr(c, obase + 0x54, 2, c->seg[VM_SEG_DS].selector);
        sys_wr(c, obase + 0x58, 2, c->seg[VM_SEG_FS].selector); sys_wr(c, obase + 0x5C, 2, c->seg[VM_SEG_GS].selector);
    } else {
        sys_wr(c, obase + 14, 2, ret_eip); sys_wr(c, obase + 16, 2, oEFL);
        for (UINT32 i = 0; i < 8; i++) sys_wr(c, obase + 18 + 2u*i, 2, (UINT32)c->gpr[i]);
        sys_wr(c, obase + 34, 2, c->seg[VM_SEG_ES].selector); sys_wr(c, obase + 36, 2, c->seg[VM_SEG_CS].selector);
        sys_wr(c, obase + 38, 2, c->seg[VM_SEG_SS].selector); sys_wr(c, obase + 40, 2, c->seg[VM_SEG_DS].selector);
    }
    if (source == TSW_CALL || source == TSW_INT) sys_wr(c, nbase, 2, c->tr.selector);   /* 백링크 */

    /* ── STEP 6: 새 TSS 읽기 (짚어 뒀으니 실패는 없다) ───────────────────────── */
    UINT32 nEIP = 0, nEFL = 0, nGPR[8] = {0}, nCR3 = 0, tmp;
    UINT16 nES = 0, nCS = 0, nSS = 0, nDS = 0, nFS = 0, nGS = 0, nLDT = 0; UINT32 trap = 0;
    UINT32 ng_; const UINT8 *np_ = n32 ? sys_host(c, nbase + 0x1C, 0x66 - 0x1C, &ng_) : NULL;   /* §tss-batch */
    if (np_) {
        nCR3 = hr32(np_ + 0x00); nEIP = hr32(np_ + 0x04); nEFL = hr32(np_ + 0x08);
        for (UINT32 i = 0; i < 8; i++) nGPR[i] = hr32(np_ + 0x0C + 4u*i);
        nES = hr16(np_ + 0x2C); nCS = hr16(np_ + 0x30); nSS = hr16(np_ + 0x34); nDS = hr16(np_ + 0x38);
        nFS = hr16(np_ + 0x3C); nGS = hr16(np_ + 0x40); nLDT = hr16(np_ + 0x44);
        trap = hr16(np_ + 0x48);
    } else if (n32) {
        sys_rd(c, nbase + 0x1C, 4, &nCR3); sys_rd(c, nbase + 0x20, 4, &nEIP); sys_rd(c, nbase + 0x24, 4, &nEFL);
        for (UINT32 i = 0; i < 8; i++) sys_rd(c, nbase + 0x28 + 4u*i, 4, &nGPR[i]);
        UINT32 s[7];
        for (UINT32 i = 0; i < 7; i++) { s[i] = 0; sys_rd(c, nbase + 0x48 + 4u*i, 2, &s[i]); }
        nES = (UINT16)s[0]; nCS = (UINT16)s[1]; nSS = (UINT16)s[2]; nDS = (UINT16)s[3];
        nFS = (UINT16)s[4]; nGS = (UINT16)s[5]; nLDT = (UINT16)s[6];
        sys_rd(c, nbase + 0x64, 2, &trap);
    } else {
        sys_rd(c, nbase + 14, 2, &nEIP); sys_rd(c, nbase + 16, 2, &nEFL);
        /* ★286 TSS 의 상위 워드 — 오라클이 갈린다: Bochs 0xFFFF · QEMU 유지 · **86Box(정본)·KVM(HV 축)
         *   은 0 확장**.  정본과 우리 HV 축이 같은 쪽이라 0 확장 (tcputss 의 286 케이스가 이 축을 문다). */
        for (UINT32 i = 0; i < 8; i++) { tmp = 0; sys_rd(c, nbase + 18 + 2u*i, 2, &tmp); nGPR[i] = tmp; }
        UINT32 s[5];
        for (UINT32 i = 0; i < 5; i++) { s[i] = 0; sys_rd(c, nbase + 34 + 2u*i, 2, &s[i]); }
        nES = (UINT16)s[0]; nCS = (UINT16)s[1]; nSS = (UINT16)s[2]; nDS = (UINT16)s[3]; nLDT = (UINT16)s[4];
    }
    /* ── STEP 7: 새 busy ─────────────────────────────────────────────────────── */
    if (source != TSW_IRET) { UINT32 b; sys_rd(c, ndesc + 5, 1, &b); sys_wr(c, ndesc + 5, 1, b | 0x02u); }

    /* ── 커밋: STEP 8~11 ────────────────────────────────────────────────────── */
    c->tr = ntss; c->tr.attrib |= 0x02u;                    /* TR = 새 TSS, busy */
    g_ldttr_dirty = TRUE;
    cr_store(c, 0, (UINT32)(c->cr0 | 0x8u));                /* CR0.TS */
    if (c->hv && c->hv->ops->get_dr7 && c->hv->ops->set_dr7)
        c->hv->ops->set_dr7(c->hv, c->hv->ops->get_dr7(c->hv) & ~0x155ull);   /* L0-3·LE */
    if (source == TSW_CALL || source == TSW_INT) nEFL |= (1u << 14);          /* NT */
    c->rflags = ((UINT64)nEFL & (0x001F7FD5ull | c->efl_id)) | 0x2ull;   /* ID only on a part with CPUID (§cpu-part) */
    c->rip = nEIP;
    for (UINT32 i = 0; i < 8; i++) c->gpr[i] = nGPR[i];
    c->int_shadow = 0;
    c->jit_mode_dirty = 1u;
    /* 셀렉터부터 채우고 캐시는 전부 무효 (Bochs) — 아래서 검증되는 것만 채운다 */
    vm_seg_t fs_keep = c->seg[VM_SEG_FS], gs_keep = c->seg[VM_SEG_GS];
    c->seg[VM_SEG_CS].selector = nCS; c->seg[VM_SEG_SS].selector = nSS; c->seg[VM_SEG_DS].selector = nDS;
    c->seg[VM_SEG_ES].selector = nES; c->seg[VM_SEG_FS].selector = nFS; c->seg[VM_SEG_GS].selector = nGS;
    for (int s = VM_SEG_ES; s <= VM_SEG_GS; s++) c->seg[s].attrib = 0;
    /* ★286 TSS 에는 FS/GS 가 없다 — Bochs 는 null 로 만들지만 **86Box(정본)·KVM 은 건드리지 않는다**.
     *   정본을 따라 그대로 둔다 (위 attrib=0 을 되돌린다). */
    if (!n32) { c->seg[VM_SEG_FS] = fs_keep; c->seg[VM_SEG_GS] = gs_keep; }
    jit_segfb_all(c);   /* §seg-bounds — 태스크 전환: 여섯 다 */
    /* null 셀렉터의 hidden base/limit: mov Sreg,0 은 «옛 값 유지»(실기 AMD 관찰, load_seg_protected_ex)
     *   이지만 태스크 스위치의 null 적재는 KVM(HV 축)이 0 으로 놓는다 — 스윕이 그 바이트를 물었다.
     *   여기서는 HV 축과 같이 0. */
    c->ldtr.selector = nLDT; c->ldtr.attrib = 0; c->ldtr.base = 0; c->ldtr.limit = 0;
    if (n32 && (c->cr0 & (1ull << 31))) cr_store(c, 3, nCR3);   /* 값이 같아도 TLB 를 비운다 */
    dview_begin();                                               /* §dview — 새 CR3 아래 커밋 뒤 서술자 (최대 일곱) */
    UINT8 ncpl = (nEFL & (UINT32)RFLAGS_VM) ? 3u : (UINT8)(nCS & 3u);
    c->cpl = ncpl;
    /* LDTR */
    if (nLDT & 0x4u) return tss_post_fault(c, 10, (UINT16)(nLDT & 0xFFFCu));
    if (nLDT & 0xFFFCu) {
        UINT8 ld[8]; UINT32 dl; BOOLEAN lb;
        if (!tss_fetch_desc(c, nLDT, ld, &dl, &lb)) return tss_post_desc_fault(c, nLDT, dl, lb);
        if ((ld[5] & 0x1Fu) != 0x02u)  return tss_post_fault(c, 10, (UINT16)(nLDT & 0xFFFCu));   /* S=0 type 2 */
        if ((ld[5] & 0x80u) == 0)      return tss_post_fault(c, 10, (UINT16)(nLDT & 0xFFFCu));
        desc_to_seg(ld, nLDT, &c->ldtr);
    }
    if (nEFL & (UINT32)RFLAGS_VM) {
        load_seg_realmode(c, VM_SEG_SS, nSS); load_seg_realmode(c, VM_SEG_DS, nDS);
        load_seg_realmode(c, VM_SEG_ES, nES); load_seg_realmode(c, VM_SEG_CS, nCS);
        if (n32) { load_seg_realmode(c, VM_SEG_FS, nFS); load_seg_realmode(c, VM_SEG_GS, nGS); }
    } else {
        /* SS — null → #TS(0) · 쓰기 가능한 데이터(#TS) · P(#SS) · DPL == CS.RPL == SS.RPL (#TS) */
        if ((nSS & 0xFFFCu) == 0) return tss_post_fault(c, 10, 0);
        { UINT8 sd[8]; UINT32 dl; BOOLEAN lb;
          if (!tss_fetch_desc(c, nSS, sd, &dl, &lb)) return tss_post_desc_fault(c, nSS, dl, lb);
          UINT8 acc = sd[5];
          if ((acc & 0x18u) != 0x10u || (acc & 0x02u) == 0) return tss_post_fault(c, 10, (UINT16)(nSS & 0xFFFCu));
          if ((acc & 0x80u) == 0) return tss_post_fault(c, 12, (UINT16)(nSS & 0xFFFCu));
          UINT8 dpl = (acc >> 5) & 3u;
          if (dpl != (nCS & 3u) || dpl != (nSS & 3u)) return tss_post_fault(c, 10, (UINT16)(nSS & 0xFFFCu));
          if ((acc & 0x01u) == 0) { sd[5] = acc | 0x01u; write_desc_byte(c, dl, 5u, sd[5]); }
          desc_to_seg(sd, nSS, &c->seg[VM_SEG_SS]); jit_segfb_one(c, VM_SEG_SS); }
        BOOLEAN f; step_res_t r;
        r = tss_load_data_seg(c, VM_SEG_DS, nDS, (UINT8)(nCS & 3u), &f); if (f) return r;
        r = tss_load_data_seg(c, VM_SEG_ES, nES, (UINT8)(nCS & 3u), &f); if (f) return r;
        if (n32) {                                            /* 286 TSS: FS/GS 불변 (위) */
            r = tss_load_data_seg(c, VM_SEG_FS, nFS, (UINT8)(nCS & 3u), &f); if (f) return r;
            r = tss_load_data_seg(c, VM_SEG_GS, nGS, (UINT8)(nCS & 3u), &f); if (f) return r;
        }
        /* CS — null → #TS · 코드(#TS) · 비순응 DPL==RPL / 순응 DPL<=RPL (#TS) · P(#NP) */
        if ((nCS & 0xFFFCu) == 0) return tss_post_fault(c, 10, 0);
        { UINT8 cd[8]; UINT32 dl; BOOLEAN lb;
          if (!tss_fetch_desc(c, nCS, cd, &dl, &lb)) return tss_post_desc_fault(c, nCS, dl, lb);
          UINT8 acc = cd[5];
          if ((acc & 0x18u) != 0x18u) return tss_post_fault(c, 10, (UINT16)(nCS & 0xFFFCu));
          UINT8 dpl = (acc >> 5) & 3u;
          if (!(acc & 0x04u) && dpl != (nCS & 3u)) return tss_post_fault(c, 10, (UINT16)(nCS & 0xFFFCu));
          if ( (acc & 0x04u) && dpl >  (nCS & 3u)) return tss_post_fault(c, 10, (UINT16)(nCS & 0xFFFCu));
          if ((acc & 0x80u) == 0) return tss_post_fault(c, 11, (UINT16)(nCS & 0xFFFCu));
          if ((acc & 0x01u) == 0) { cd[5] = acc | 0x01u; write_desc_byte(c, dl, 5u, cd[5]); }
          desc_to_seg(cd, nCS, &c->seg[VM_SEG_CS]); jit_segfb_one(c, VM_SEG_CS); }
    }
    /* T 비트 → 새 태스크 첫 명령 앞의 #DB (DR6.BT) */
    if (n32 && (trap & 1u)) {
        if (c->hv && c->hv->ops->get_dr6 && c->hv->ops->set_dr6)
            c->hv->ops->set_dr6(c->hv, c->hv->ops->get_dr6(c->hv) | (1ull << 15));
        fault_deliver_rf(c->hv, c, 1, -1);
        return STEP_OK;
    }
    /* INT 원천의 오류 코드 — 새 스택에 (TSS 폭으로) */
    if (push_err) {
        UINT32 w = n32 ? 4u : 2u;
        BOOLEAN ss32 = vm_seg_is_32bit(c->seg[VM_SEG_SS]);
        UINT64 sp = ss32 ? c->gpr[4] : (c->gpr[4] & 0xFFFFull);
        UINT64 np = ss32 ? (UINT32)(sp - w) : ((sp - w) & 0xFFFFu);
        if (!stack_probe(c, np, w) || !stack_write(c, np, w, errcode))
            return g_pgflt_set ? pg_deliver_fault(c->hv, c) : tss_post_fault(c, 12, 0);
        if (ss32) c->gpr[4] = np; else c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | np;
    }
    if (c->rip > c->seg[VM_SEG_CS].limit) return tss_post_fault(c, 13, 0);   /* EIP > CS.limit → #GP(0) */
    return STEP_OK;
}

/* 입구 공용 — 「TSS 디스크립터 사전 검사」 (Bochs jump_protected/call_protected 의 TSS 갈래
 * 와 task_gate): `sel` 은 TSS 셀렉터(태스크 게이트면 게이트가 준 것).  JMP/CALL 은 게이트/
 * TSS 의 DPL ≥ CPL·RPL 을 «호출자가» 이미 봤다.  TI=1 → #GP(sel) · 한도 밖 → #GP(sel) ·
 * available TSS 가 아니면 #GP(sel) · P=0 → #NP(sel).  OK 면 d 에 디스크립터. */
static pmseg_res_t tss_precheck_avail(jit_cpu_t *c, UINT16 sel, UINT8 d[8])
{
    if (sel & 0x4u) return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    UINT32 dl; BOOLEAN lb;
    if (!tss_fetch_desc(c, sel, d, &dl, &lb)) return lb ? pm_fault(13, (UINT16)(sel & 0xFFFCu)) : PMSEG_FALLBACK;
    UINT8 t = d[5] & 0x1Fu;
    if (t != 0x01u && t != 0x09u) return pm_fault(13, (UINT16)(sel & 0xFFFCu));
    if ((d[5] & 0x80u) == 0)       return pm_fault(11, (UINT16)(sel & 0xFFFCu));
    return PMSEG_OK;
}
/* JMP/CALL 의 목적지 셀렉터 `gsel` 이 avail TSS(1/9) 또는 태스크 게이트(5) 일 때 —
 * `gd` 는 그 디스크립터.  Bochs: 게이트/TSS DPL < CPL → #GP(gsel) · DPL < RPL → #GP(gsel);
 * 태스크 게이트면 P(#NP(gsel)) 뒤 게이트가 가리키는 TSS 를 precheck.  STEP_OK/FALLBACK/폴트. */
static step_res_t tss_from_jmp_call(jit_cpu_t *c, UINT16 gsel, const UINT8 gd[8], int source, UINT32 ret_eip)
{
    UINT8 gacc = gd[5], gdpl = (gacc >> 5) & 3u;
    if (gdpl < c->cpl || gdpl < (gsel & 3u)) { pm_fault(13, (UINT16)(gsel & 0xFFFCu)); return pm_deliver_fault(c->hv, c); }
    UINT16 tsel; UINT8 d[8];
    if ((gacc & 0x1Fu) == 0x05u) {                            /* 태스크 게이트 */
        if ((gacc & 0x80u) == 0) { pm_fault(11, (UINT16)(gsel & 0xFFFCu)); return pm_deliver_fault(c->hv, c); }
        tsel = (UINT16)((UINT32)gd[2] | ((UINT32)gd[3] << 8));
        pmseg_res_t r = tss_precheck_avail(c, tsel, d);
        if (r == PMSEG_FAULT)    return pm_deliver_fault(c->hv, c);
        if (r == PMSEG_FALLBACK) return STEP_FALLBACK;
    } else {                                                  /* avail TSS 직접 */
        tsel = gsel;
        if (tsel & 0x4u) { pm_fault(13, (UINT16)(tsel & 0xFFFCu)); return pm_deliver_fault(c->hv, c); }
        if ((gacc & 0x80u) == 0) { pm_fault(11, (UINT16)(tsel & 0xFFFCu)); return pm_deliver_fault(c->hv, c); }
        for (int i = 0; i < 8; i++) d[i] = gd[i];
    }
    return tss_switch(c, tsel, d, source, ret_eip, FALSE, 0);
}

/* CALL far through a 286/386 CALL GATE (Bochs call_protected CALL_GATE path).
 * Reached from ih_callf when the far-CALL selector resolved to a gate/TSS
 * descriptor (pm_check_cs → PMSEG_FALLBACK).  Implements the two common success
 * shapes and defers everything else to the VM (STEP_FALLBACK), which raises the
 * architecturally-correct #GP/#NP/#SS or handles the unmodeled form:
 *   - same-privilege gate (target CS DPL == CPL, or conforming): push the return
 *     CS:(E)IP on the current stack, jump; CPL unchanged.
 *   - ring change to ring 0 (non-conforming, target DPL 0 < CPL): load SS0:ESP0
 *     from the TSS, push [SS, ESP, CS, EIP] on that stack, jump at CPL 0.  The
 *     frame layout is exactly what ih_retf's outer-privilege return pops.
 * Parameter-copy gates (pcount != 0) and ring changes to a non-zero inner ring
 * fall back (rare; CauseWay's ring3->ring0 mode-switch gate is pcount 0).  `gsel`
 * is the gate selector; the far-pointer offset operand is IGNORED (the gate
 * supplies the entry offset). */
static step_res_t callf_via_gate(jit_cpu_t *c, UINT8 ilen, UINT16 gsel)
{
    g_far_gate = 1;                                  /* §pacer — 게이트를 지났다 */
    BOOLEAN gti = (gsel >> 2) & 1u;
    UINT64  gtb = gti ? c->ldtr.base : c->gdtr.base;
    UINT8   gd[8];
    if (!read_desc8(c, (UINT32)(gtb + (gsel & 0xFFF8u)), gd)) return callf_bail(CALLF_GATE_DESC_PAGED); /* paged desc → VM */
    UINT8   gacc  = gd[5];
    UINT8   gtype = gacc & 0x1Fu;
    g_callf_gtype = gtype;                     /* diag: descriptor type at the target selector */
    BOOLEAN gate32;
    if      (gtype == 0x0Cu) gate32 = TRUE;    /* 386 call gate */
    else if (gtype == 0x04u) gate32 = FALSE;   /* 286 call gate */
    else if (gtype == 0x01u || gtype == 0x09u || gtype == 0x05u)
        return tss_from_jmp_call(c, gsel, gd, TSW_CALL, (UINT32)(c->rip + ilen));   /* §tss-switch (Bochs call_protected TSS/task-gate) */
    else return callf_bail(CALLF_GATE_TSS_TASKGATE); /* 그 밖의 시스템 타입 → VM */
    if ((gacc & 0x80u) == 0) return callf_bail(CALLF_GATE_NP);   /* gate P=0 → #NP → VM */
    UINT8 cpl  = c->cpl;
    UINT8 gdpl = (gacc >> 5) & 3u;
    if (gdpl < cpl || gdpl < (gsel & 3u)) return callf_bail(CALLF_GATE_PRIV); /* gate priv → #GP(gsel) → VM */

    UINT16 tsel = (UINT16)((UINT32)gd[2] | ((UINT32)gd[3] << 8));
    UINT32 toff = gate32 ? ((UINT32)gd[0] | ((UINT32)gd[1] << 8)
                          | ((UINT32)gd[6] << 16) | ((UINT32)gd[7] << 24))
                         : ((UINT32)gd[0] | ((UINT32)gd[1] << 8));
    if ((tsel & 0xFFFCu) == 0) return callf_bail(CALLF_GATE_NULL_TGT); /* null target → #GP(0) → VM */
    /* gd[4] & 0x1F = parameter count: copied from the caller's stack ONLY on a
     * ring change (handled in that path below); a same-privilege gate ignores it. */

    vm_seg_t ncs; UINT8 tdpl;
    if (pm_seg_walk_code(c, tsel, &ncs, &tdpl) != PMSEG_OK) return callf_bail(CALLF_GATE_CS_WALK); /* bad/paged CS → VM */
    BOOLEAN conforming = (ncs.attrib & 0x04u) != 0;
    if (tdpl > cpl)       return callf_bail(CALLF_GATE_CS_LESSPRIV); /* target less-priv → #GP → VM */
    if (toff > ncs.limit) return callf_bail(CALLF_GATE_OFF_LIMIT);   /* entry > CS limit → #GP(0) → VM */

    UINT8  es   = gate32 ? 4u : 2u;                             /* pushed element size */
    UINT32 oeip = (UINT32)(c->rip + ilen);                      /* return EIP (past the CALLF) */
    UINT16 ocs  = (UINT16)c->seg[VM_SEG_CS].selector;

    if (!conforming && tdpl < cpl) {
        /* ---- ring change to a more-privileged level (new CPL = tdpl) ---- */
        if (tdpl != 0) return callf_bail(CALLF_GATE_RING_NONZERO);  /* only ring-0 TSS stack modeled */
        UINT16 ss0; UINT32 esp0;
        if (!tss_ring0_stack_any(c, &ss0, &esp0)) return callf_bail(CALLF_GATE_TSS_STACK);
        vm_seg_t nss;
        if (pm_seg_walk_data(c, ss0, &nss, tdpl) != PMSEG_OK) return callf_bail(CALLF_GATE_SS_WALK);
        if (((nss.attrib >> 5) & 3u) != tdpl) return callf_bail(CALLF_GATE_SS_DPL);   /* SS.DPL == new CPL */
        if ((ss0 & 3u) != tdpl)               return callf_bail(CALLF_GATE_SS_RPL);   /* SS.RPL == new CPL */
        BOOLEAN nss32 = vm_seg_is_32bit(nss);
        UINT32  sp0   = nss32 ? esp0 : (esp0 & 0xFFFFu);
        UINT16  oss   = (UINT16)c->seg[VM_SEG_SS].selector;
        BOOLEAN oss32 = vm_seg_is_32bit(c->seg[VM_SEG_SS]);
        UINT32  oesp  = oss32 ? (UINT32)c->gpr[4] : (UINT32)(c->gpr[4] & 0xFFFFu);
        /* Frame on the new ring stack, high→low: SS, ESP, [pcount params copied
         * from the caller's stack top], CS, EIP.  The 286/386 call gate copies
         * pcount (E)words from the OLD stack so the ring-0 callee finds them just
         * above the return CS:IP — exactly where a same-ring near call would put
         * them (Intel SDM "stack switch on inter-level CALL"). */
        UINT32 pcount = (UINT32)(gd[4] & 0x1Fu);               /* 0..31 words/dwords */
        UINT32 nslots = 4u + pcount;                           /* SS,ESP + params + CS,EIP */
        UINT32 param[31];
        for (UINT32 k = 0; k < pcount; k++) {                  /* read params from OLD stack (pre-commit) */
            UINT32 optr = oesp + es*k;
            if (!oss32) optr &= 0xFFFFu;
            UINT32 pgpa;
            if (!xlate(c, (UINT32)(c->seg[VM_SEG_SS].base + optr), es, &pgpa)) return callf_bail(CALLF_GATE_PARAM_PAGED);
            param[k] = (es == 2u) ? mem_read16(pgpa) : mem_read32(pgpa);
        }
        UINT32 fval[35];                                       /* high→low: SS,ESP,param[n-1..0],CS,EIP */
        fval[0] = oss; fval[1] = oesp;
        for (UINT32 k = 0; k < pcount; k++) fval[2u + k] = param[pcount - 1u - k];
        fval[2u + pcount] = ocs; fval[3u + pcount] = oeip;
        UINT32 slot[35];
        for (UINT32 k = 1; k <= nslots; k++) {                 /* xlate each new slot (fault-before-commit) */
            UINT32 ptr = sp0 - es*k;
            if (!nss32) ptr &= 0xFFFFu;
            if (!xlate(c, (UINT32)(nss.base + ptr), es, &slot[k-1])) return callf_bail(CALLF_GATE_SLOT_PAGED);
        }
        for (UINT32 k = 0; k < nslots; k++) {
            if (es == 2u) mem_write16(slot[k], (UINT16)fval[k]);
            else          mem_write32(slot[k], fval[k]);
        }
        /* commit — no fault past here */
        nss.selector = (UINT16)((ss0 & 0xFFFCu) | tdpl);
        c->seg[VM_SEG_SS] = nss; jit_segfb_one(c, VM_SEG_SS);
        UINT32 newsp = sp0 - nslots*es;
        if (nss32) c->gpr[4] = newsp;
        else       c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | (newsp & 0xFFFFu);
        ncs.selector = (UINT16)((tsel & 0xFFFCu) | tdpl);
        c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
        c->cpl = tdpl;
        c->rip = toff;
        c->int_shadow = 0;
        return STEP_OK;
    }

    /* ---- same-privilege gate: push return CS:(E)IP on the current stack ---- */
    BOOLEAN ss32 = vm_seg_is_32bit(c->seg[VM_SEG_SS]);
    UINT32  sp   = ss32 ? (UINT32)c->gpr[4] : (UINT32)(c->gpr[4] & 0xFFFFu);
    UINT64  o_cs = (UINT64)sp - es, o_ip = (UINT64)sp - 2u*es;
    if (!ss32) { o_cs &= 0xFFFFu; o_ip &= 0xFFFFu; }
    if (!stack_probe(c, o_cs, es) || !stack_probe(c, o_ip, es)) return callf_bail(CALLF_GATE_SAMEPRIV_PROBE);
    /* §ac-stack — 반환값을 존중한다.  프로브가 #PF/#SS 를 걸렀어도 #AC 는 남아 있고
     * (그건 stack_write 안에 있다), 정렬이 균일하므로 실패하면 «첫» 슬롯이다. */
    if (!stack_write(c, o_cs, es, ocs)) return STEP_FALLBACK;
    if (!stack_write(c, o_ip, es, oeip)) return STEP_FALLBACK;
    UINT32 newsp = sp - 2u*es;
    if (ss32) c->gpr[4] = newsp;
    else      c->gpr[4] = (c->gpr[4] & ~0xFFFFull) | (newsp & 0xFFFFu);
    ncs.selector = (UINT16)((tsel & 0xFFFCu) | cpl);           /* CPL unchanged */
    c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
    c->rip = toff;
    c->int_shadow = 0;
    return STEP_OK;
}

/* Far CALL (CALLF ptr16:16 / m16:16) — push CS:IP, load CS, jump.  Real-mode /
 * V86 16-bit only (PM far = gate/descriptor → slow path).  Reads the far target
 * from the lowered operand (LOP_FARPTR direct / LOP_MEM indirect) — no Zydis
 * operand needed in the entry.  Mirrors the far branch of the CALL case. */
static step_res_t ih_callf_(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, UINT16 fsel, UINT32 foff);
step_res_t ih_callf(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, UINT16 fsel, UINT32 foff)
{
    BOOLEAN rm = far_rm(c); UINT8 cpl0 = c->cpl;
    step_res_t r;
    g_far_gate = 0;
    r = ih_callf_(c, ilen, mode, opw, fsel, foff);
    if (r == STEP_OK)
        jit_pace_ev(c, rm ? CPU_EV_CALLF_RM
                      : g_far_gate ? (c->cpl != cpl0 ? CPU_EV_CALLF_GATE_INNER : CPU_EV_CALLF_GATE)
                      : CPU_EV_CALLF_PM, 1);
    return r;
}
static step_res_t ih_callf_(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, UINT16 fsel, UINT32 foff)
{
    (void)mode;
    if (!seg_is_realmode_style(c)) {
        /* PM same-privilege far call — direct ptr16:16/32 or indirect
         * m16:16/32: resolve the far target, check+walk the code segment
         * (pm_check_cs = Bochs call_protected's check_cs; #GP/#NP on a bad
         * selector delivered in-jit, nothing committed), push the return
         * CS:(E)IP, load CS:(E)IP at the unchanged CPL.  Operand size selects
         * the far-pointer width (m16:16 vs m16:32) AND the pushed element size
         * (Bochs call_protected os16/os32: CS then (E)IP, each operand-wide);
         * SS.D selects SP vs ESP.  Privilege change (non-conforming DPL≠CPL →
         * #GP, NOT a ring switch — inner rings only via call gates), call
         * gates/TSS (live system descriptors), and paged targets fall back. */
        UINT32  w     = (opw == 4) ? 4u : 2u;               /* far-ptr offset + push width */
        BOOLEAN ssz32 = vm_seg_is_32bit(c->seg[VM_SEG_SS]);
        UINT64  spmask = ssz32 ? 0xFFFFFFFFull : 0xFFFFull;
        UINT32 newip = (w == 4) ? foff : (foff & 0xFFFFu); UINT16 newcs = fsel;
        g_callf_newcs = newcs;                     /* diag: resolved target selector */
        UINT8 cpl = c->cpl;                        /* tracked CPL, not CS.RPL (fake-CPL sweep) */
        vm_seg_t ncs; UINT8 tdpl;
        pmseg_res_t r = pm_check_cs(c, newcs, (UINT8)(newcs & 3u), cpl, &ncs, &tdpl);
        if (r == PMSEG_FAULT)  return pm_deliver_fault(c->hv, c);
        if (r != PMSEG_OK)     return callf_via_gate(c, ilen, newcs);  /* call gate / TSS */
        UINT32 retip = (UINT32)(c->rip + ilen);
        if (w == 2) retip &= 0xFFFFu;
        UINT64 sp     = (ssz32 ? c->gpr[4] : (c->gpr[4] & 0xFFFFull)) & spmask;
        UINT64 csslot = (sp - w)      & spmask;    /* CS at the higher address */
        UINT64 ipslot = (sp - 2u * w) & spmask;    /* (E)IP below it; final SP = ipslot */
        if (!stack_probe(c, ipslot, w) || !stack_probe(c, csslot, w)) return callf_bail(CALLF_SAMEPRIV_STACK_PROBE);
        if (newip > ncs.limit) {                   /* branch_far: (E)IP > limit → #GP(0).
                                                    * SP/CS/IP untouched (Bochs commits
                                                    * ESP only after branch_far). */
            pm_fault(13, 0);
            return pm_deliver_fault(c->hv, c);
        }
        stack_write(c, csslot, w, (UINT64)c->seg[VM_SEG_CS].selector);  /* pre-probed */
        stack_write(c, ipslot, w, (UINT64)retip);
        c->gpr[4] = ssz32 ? ipslot : ((c->gpr[4] & ~0xFFFFull) | (ipslot & 0xFFFFull));
        ncs.selector = (UINT16)((newcs & 0xFFFCu) | cpl);  /* CPL unchanged → CS RPL = CPL */
        c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
        c->rip = newip;
        return STEP_OK;
    }
    /* ── 리얼/V86 — Bochs `call_far32`/`call_far16` 의 리얼 팔.  ★32 비트 폼도 여기다
     *   (2026-09-11): `disp32 > CS.limit → #GP(0)` · push32 CS · push32 EIP · CS 적재 ·
     *   `EIP = disp32`.  16 비트 폼은 오프셋이 한계를 넘을 수 없어 검사가 없다.
     * ★32 비트 SS(언리얼)는 그대로 물러선다 — SS.D 는 번역 시점 상수가 아니다. */
    if (vm_seg_is_32bit(c->seg[VM_SEG_SS])) return STEP_FALLBACK;
    UINT32 w = (opw == 4) ? 4u : 2u;
    UINT32 retip = (UINT32)(c->rip + ilen);
    if (w == 2u) retip &= 0xFFFFu;
    UINT16 sp    = (UINT16)(c->gpr[4] & 0xFFFFu);
    if (!seg_is_realmode_style(c)) return STEP_FALLBACK;
    UINT16 newcs = fsel; UINT32 newip = (w == 4u) ? foff : (foff & 0xFFFFu);
    if (w == 4u && newip > c->seg[VM_SEG_CS].limit) {      /* Bochs: CS.LIMIT 은 리얼/V86 에서 안 바뀐다 */
        if (!(c->cr0 & 1u)) return STEP_FALLBACK;           /* 리얼모드 #GP → VM (IVT) — 이 파일의 규약 */
        pm_fault(13, 0);
        return pm_deliver_fault(c->hv, c);
    }
    if (!stack_probe(c, (UINT16)(sp - w), w) ||
        !stack_probe(c, (UINT16)(sp - 2u * w), w))  return STEP_FALLBACK;
    if (w == 4u) { rm_push32(c, (UINT32)c->seg[VM_SEG_CS].selector); rm_push32(c, retip); }
    else         { rm_push16(c, (UINT16)c->seg[VM_SEG_CS].selector); rm_push16(c, (UINT16)retip); }
    load_seg_realmode(c, VM_SEG_CS, newcs);
    c->rip = newip;
    return STEP_OK;
}

/* INC/DEC — preserve CF (do_inc/do_dec).  One operand, read-modify-write.  Split
 * per mnemonic + a reg fast variant (ih_*_r) that jit_scalar_entry picks when the
 * operand is a GPR. */

/* NEG — 0 - x, flags as SUB (CF = x!=0). */

/* NOT — ~x, no flags. */

/* (SHL/SHR/SAR/ROL/ROR/RCL/RCR have no scalar handler: every reg/mem form is emitted
 * inline by emit_shift; only a pathological F2/F3-prefixed shift would have reached a
 * handler-CALL, and that falls back to the VM.) */

/* LEA — dest reg <- effective-address OFFSET (no segment base, no translation). */



/* XCHG — swap two operands.  Read both before writing either (reg<->reg safe). */


/* Near JMP — rel imm / indirect reg|mem.  Far is gated to the slow path. */

/* LOOP/LOOPE/LOOPNE — decrement (E)CX (address-size width), branch rel8. */

/* (LEAVE = C9 is emitted inline via jit_helper_leave; no scalar handler.) */

/* ENTER imm16(alloc), imm8(level) — make a stack frame (counterpart to LEAVE).
 * push (E)BP; frame_temp = (E)SP; for nesting level n>0 copy the n-1 enclosing
 * frame pointers (the Pascal "display") then push frame_temp; (E)SP -= alloc;
 * (E)BP = frame_temp.  Stack-addr size = SS.B and must match the operand size
 * (like LEAVE — mixed size → VM).  All reads/probes precede any write so a
 * paged/absent stack falls back on a clean boundary.  Mirrors Bochs
 * cpu/stack16.cc ENTER16_IwIb (display reads are from the old frame, above the
 * new pushes, so read-then-write is equivalent to the interleaved form). */
/* ★«규칙» 한 벌 — 프레임을 세운다 (probe 전부 → write 전부 → SP/BP 커밋).  정본 핸들러
 * (`ih_enter`)와 번역 코드의 겹(`jit_helper_enter`)이 같은 함수를 부른다.
 * FALSE = 스택 폴트 (아무것도 안 바꿨다 — VM/JIT가 다시 하고 전달한다). */
static BOOLEAN enter_frame(jit_cpu_t *c, UINT32 wo, UINT32 alloc, UINT8 level)
{
    /* Operand size and stack size are INDEPENDENT (Bochs ENTER16/ENTER32 ×
     * SS.d_b): the operand size `wo` is the push / frame-pointer / display
     * element width and the BP-vs-EBP result register; the stack size selects
     * SP vs ESP (spmask) for the running pointer and BP-base addressing.  The
     * mixed case (16-bit ENTER on a 32-bit stack) is the DOS4GW dispatch
     * prologue `enter 0,0` @ 80:ba4 that fired every Doom IRQ frame. */
    BOOLEAN ssz32 = vm_seg_is_32bit(c->seg[VM_SEG_SS]);
    UINT64 spmask = ssz32 ? 0xFFFFFFFFull : 0xFFFFull;  /* SP vs ESP wrap */

    UINT64 sp = c->gpr[4] & spmask;
    UINT64 bp = c->gpr[5] & spmask;            /* (E)BP base for display ADDRESSING (stack width) */
    /* The pushed old-(E)BP VALUE is at OPERAND width, NOT stack width: ENTER32 on a
     * 16-bit stack pushes the full EBP (Bochs ENTER32 ⊥ SS.d_b).  Masking by spmask
     * (as `bp` does for addressing) would drop EBP[31:16] — visible only in the
     * wo=4/16-bit-stack mix, since wo<=stack the store width re-truncates anyway. */
    UINT64 bp_push = c->gpr[5] & width_mask(wo);

    UINT64 cur        = (sp - wo) & spmask;    /* (E)SP after the (E)BP push */
    UINT64 frame_temp = cur;

    UINT64 paddr[33], pval[33]; UINT32 np = 0;
    paddr[np] = cur; pval[np] = bp_push; np++;  /* push old (E)BP at operand width */

    if (level > 0) {
        UINT64 tbp = bp;
        for (UINT8 i = 1; i < level; i++) {     /* level-1 display copies */
            tbp = (tbp - wo) & spmask;
            UINT64 dv;
            if (!stack_read(c, tbp, wo, &dv)) return FALSE;
            cur = (cur - wo) & spmask;
            paddr[np] = cur; pval[np] = dv; np++;
        }
        cur = (cur - wo) & spmask;
        paddr[np] = cur; pval[np] = frame_temp; np++;   /* push frame pointer */
    }

    UINT64 final_sp = (cur - alloc) & spmask;

    /* probe every push slot + the final-SP touch before any mutation */
    for (UINT32 i = 0; i < np; i++)
        if (!stack_probe(c, paddr[i], wo)) return FALSE;
    if (!stack_probe(c, final_sp, wo)) return FALSE;

    for (UINT32 i = 0; i < np; i++)
        stack_write(c, paddr[i], wo, pval[i]);   /* pre-probed: cannot fail */

    /* SP result at stack width; BP result at operand width (ENTER16 sets BP =
     * low 16 of EBP, ENTER32 sets the full EBP). */
    c->gpr[4] = ssz32 ? final_sp : ((c->gpr[4] & ~0xFFFFull) | final_sp);
    c->gpr[5] = (wo == 4) ? frame_temp
                          : ((c->gpr[5] & ~0xFFFFull) | (frame_temp & 0xFFFFull));
    return TRUE;
}
/* ★ENTER — 번역 코드의 겹.  (alloc, level, w=오퍼랜드 폭).  FALSE = bail. */
JIT_ABI BOOLEAN jit_helper_enter(jit_cpu_t *c, UINT64 alloc, UINT64 level, UINT32 w)
{ return enter_frame(c, (w == 4u) ? 4u : 2u, (UINT32)(alloc & 0xFFFFu), (UINT8)(level & 0x1Fu)); }

/* No-operand flag/convert/no-ops — one handler per mnemonic (no per-hit switch).
 * NOP/PAUSE share ih_nop (architecturally identical). */
/* CBW: AX = sign-extend(AL).  CWDE: EAX = sign-extend(AX).  The positive case
 * must CLEAR the high half (AH / high-16 of EAX), not preserve it — the old
 * `& 0xFFFF`/`& 0xFFFFFFFF` kept the prior high bits, the sign-extend bug the
 * full-state oracle caught. */

/* Bus-cycle pacing for JIT port I/O (ioport.h IOPORT_PACE_*).
 * Real port I/O stalls the CPU for the bus cycle (~1 µs ISA, ~200 ns
 * PCI); the HV path pays an equivalent cost via the IOIO VMEXIT round
 * trip, but interpreted I/O reaches the device model in ~0.3 µs — fast
 * enough to break guest delay loops calibrated in I/O-cycle counts
 * (PoP AdLib detect: 69 status reads must span the 80 µs T1 period;
 * interpreted they took 21 µs and the detect failed).  Spin out the
 * remainder in REAL time, t0 taken before the dispatch so device-model
 * time counts toward the budget — virtual time (tsc_now) and the
 * host-render clock stay in lockstep. */
/* Spin out the remainder of the bus-cycle budget.  Takes the already-resolved
 * pace_ns (callers gate the whole pace path — incl. the t0 rdtsc — on pace_ns!=0,
 * so a nopace port like the 0x3DA vretrace poll pays zero rdtsc here). */
void jit_io_pace(jit_cpu_t *c, UINT16 port, UINT64 t0, UINT32 pace_ns, UINT32 elems)
{
    /* ★§pacer §5.5 — 장부는 «버스 시간» (칩셋·버스 표, `ioport_bus_ns`) 으로 청구한다.  스스로 기다리는 것은 페이서가 없는
     *   판(JIT_PACE < 2)뿐 — 페이서가 기다리면 여기서 또 기다리면 이중이고, 기다리기만 하면 페이서가 그 몫을 갚아 지운다.
     *   `pace_ns` = 그 판의 스핀 값 (`ioport_pace_ns` — 스핀 덮어쓰기 포함), `t0` 는 스핀이 있을 때만 뜻이 있다. */
    jit_pace_ns(c, (UINT64)ioport_bus_ns(port) * elems);
    if (!pace_ns || jit_pace_paced()) return;
    UINT64 target = t0 + (UINT64)pace_ns * elems * tsc_per_us / 1000ULL;
    while (tsc_rdtsc() < target)
        __builtin_ia32_pause();
}

/* Consume an jit OUT 0xE9 that is a sweep VERIFY marker (E6 E9 = immediate-port
 * form, register-transparent); returns TRUE if it was one (caller must NOT log it as
 * e9 output).  Defined near the marker handler. */

/* MUL — one-operand unsigned (AX / DX:AX / EDX:EAX). */

/* IMUL — one-operand signed, or 2/3-operand (dest = src1*src2, truncated).
 * Operand arity inferred from which lowered slots are present. */



/* SETcc — store condition (0/1) to r/m8; no flags.  One handler per condition
 * (jit_scalar_entry picks it), so no per-execution mnemonic switch.  Mirrors the
 * slow-path SETcc case.  Unused flag locals dropped by -Wno-unused-variable. */
#undef IH_SETCC

/* PUSHA/PUSHAD — push AX,CX,DX,BX,SP(original),BP,SI,DI.  Probe the whole 8*w
 * frame before the first write (clean boundary).  Mirrors the slow-path case. */

/* POPA/POPAD — pop DI,SI,BP,(SP discarded),BX,DX,CX,AX.  Mirrors the slow case. */



/* 16/32-bit width split for the implicit-frame stack ops: the .D mnemonic is the
 * only difference, resolved once by jit_scalar_entry picking the wrapper (no
 * per-execution mnemonic read).  ih_NAME = 16-bit (w=2), ih_NAMEd = 32-bit (w=4). */

/* Far JMP (ptr16:16 / m16:16) — load CS, jump.  far_target_lop reads the target
 * from the lowered operand (LOP_FARPTR/LOP_MEM); it gates PM internally
 * (seg_is_realmode_style → FALSE).  Mirrors the far branch of the JMP case. */
static step_res_t ih_jmpf_(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, UINT16 fsel, UINT32 foff);
step_res_t ih_jmpf(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, UINT16 fsel, UINT32 foff)
{
    BOOLEAN rm = far_rm(c);
    step_res_t r = ih_jmpf_(c, ilen, mode, opw, fsel, foff);
    if (r == STEP_OK) jit_pace_ev(c, rm ? CPU_EV_JMPF_RM : CPU_EV_JMPF_PM, 1);   /* 게이트 JMP 는 아직 VM 으로 간다 */
    return r;
}
static step_res_t ih_jmpf_(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, UINT16 fsel, UINT32 foff)
{
    (void)ilen; (void)mode;
    if (!seg_is_realmode_style(c)) {
        /* PM same-privilege far jump — direct ptr16:16/ptr16:32 or indirect
         * m16:16/m16:32: resolve the target, check+walk the code segment
         * (pm_check_cs = Bochs check_cs; #GP/#NP delivered in-jit), load
         * CS:EIP at the unchanged CPL (no return frame).  Call/task gates
         * (live system descriptors) fall back to the VM.  The 32-bit form is
         * SeaBIOS transition32's PM-entry `66 EA` at f000:ec40 — the JIT-boot
         * far-jmp gap. */
        UINT32 newip = foff; UINT16 newcs = fsel;
        if (opw != 4) newip &= 0xFFFFu;            /* 16-bit operand: IP is a word */
        UINT8 cpl = c->cpl;   /* tracked CPL — NOT CS.RPL, which can be stale (a115208) */
        UINT8 rpl = (UINT8)(newcs & 3u);
        vm_seg_t ncs = {0}; UINT8 tdpl = 0;
        /* Bochs jump_protected: null → #GP(0), fetch/type/priv/present →
         * pm_check_cs (faults delivered in-jit), then the EIP-limit check
         * → #GP(0) (branch_far).  Only gate/TSS targets still fall back. */
        pmseg_res_t r = pm_check_cs(c, newcs, rpl, cpl, &ncs, &tdpl);
        if (r == PMSEG_FAULT)  return pm_deliver_fault(c->hv, c);
        if (r != PMSEG_OK) {
            /* §tss-switch — avail TSS(1/9)·태스크 게이트(5) 는 여기서 한다 (Bochs
             * jump_protected 의 그 갈래).  콜 게이트 경유 JMP 만 아직 VM. */
            { UINT8 gd[8]; UINT32 gl; BOOLEAN lb;
              if (tss_fetch_desc(c, newcs, gd, &gl, &lb) && (gd[5] & 0x10u) == 0) {
                  UINT8 t = gd[5] & 0x1Fu;
                  if (t == 0x01u || t == 0x09u || t == 0x05u)
                      return tss_from_jmp_call(c, newcs, gd, TSW_JMP, (UINT32)(c->rip + ilen));
              } }
            /* One-shot diagnostic (cold, gated by the gap-log toggle): dump the
             * target descriptor so a far-JMP fallback (gate/TSS/paged
             * descriptor) is fully visible. */
            if (g_gap_log) {
                UINT8 acc = 0, fl = 0; const char *rd = "(unreadable)";
                BOOLEAN ti = (newcs >> 2) & 1u;
                UINT64 tb = ti ? c->ldtr.base : c->gdtr.base;
                UINT32 tl = ti ? c->ldtr.limit : c->gdtr.limit;
                UINT32 doff = newcs & 0xFFF8u, ph;
                if ((UINT64)doff + 7u <= tl && xlate(c, (UINT32)(tb + doff), 8, &ph)) {
                    acc = mem_read8(ph + 5); fl = mem_read8(ph + 6); rd = "";
                }
                serial_printf("[jmpf-pm-fb] %x:%x -> newcs=%x:%x cpl=%d why=gate/sys %a"
                              "acc=%02x fl=%02x (S=%d P=%d code=%d A=%d dpl=%d DB=%d)\n",
                              (UINT64)c->seg[VM_SEG_CS].selector, c->rip,
                              (UINT64)newcs, (UINT64)newip, (UINT64)cpl, rd,
                              (UINT64)acc, (UINT64)fl,
                              (UINT64)((acc >> 4) & 1), (UINT64)((acc >> 7) & 1),
                              (UINT64)((acc >> 3) & 1), (UINT64)(acc & 1),
                              (UINT64)((acc >> 5) & 3), (UINT64)((fl >> 6) & 1));
            }
            return STEP_FALLBACK;
        }
        if (newip > ncs.limit) {                   /* branch_far: EIP > limit → #GP(0) */
            pm_fault(13, 0);
            return pm_deliver_fault(c->hv, c);
        }
        ncs.selector = (UINT16)((newcs & 0xFFFCu) | cpl);  /* CPL unchanged → CS RPL = CPL */
        c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
        c->rip = newip;
        return STEP_OK;
    }
    /* ── 리얼/V86 — Bochs `jmp_far32`/`jmp_far16` 의 리얼 팔.  ★32 비트 폼도 여기다
     *   (2026-09-11): `disp32 > CS.limit → #GP(0)` · CS 적재 · `EIP = disp32`. */
    UINT32 w = (opw == 4) ? 4u : 2u;
    if (!seg_is_realmode_style(c)) return STEP_FALLBACK;
    UINT16 newcs = fsel; UINT32 newip = (w == 4u) ? foff : (foff & 0xFFFFu);
    if (w == 4u && newip > c->seg[VM_SEG_CS].limit) {
        if (!(c->cr0 & 1u)) return STEP_FALLBACK;           /* 리얼모드 #GP → VM (IVT) */
        pm_fault(13, 0);
        return pm_deliver_fault(c->hv, c);
    }
    load_seg_realmode(c, VM_SEG_CS, newcs);
    c->rip = newip;
    return STEP_OK;
}





/* LLDT / LTR r/m16 — load LDTR / TR from a GDT selector (PM, CPL 0 only).
 * Bochs protect_ctrl.cc LLDT_Ew/LTR_Ew is the reference.  Every fault
 * condition stays a conservative fallback so the VM raises the real
 * exception (#UD in real/V86, #GP(0) on CPL>0 or LTR-null, #GP(sel) on
 * TI=1 / limit / wrong type, #NP(sel) on P=0); only the clean load is
 * interpreted:
 *   LLDT: null selector → LDTR loads with an UNUSABLE cache (attrib 0 =
 *         P clear, the format pm_seg_walk_* tests); else descriptor must
 *         be a system LDT (S=0, type 2).
 *   LTR:  descriptor must be an AVAILABLE TSS (S=0, type 1 or 9); the
 *         loaded cache is marked BUSY (type |= 2) and the busy bit is
 *         written back into the GDT descriptor itself (the side effect
 *         Bochs performs via system_write_dword).
 * The new LDTR/TR must migrate to the VMCB/VMCS at the next store_cpu or
 * the load is lost at a yield — same hole class as the LGDT/LIDT one
 * (g_dtr_dirty); RTM reloads TR around every real<->PM switch, so a lost
 * TR would break the very next ring transition's SS0:ESP0 fetch. */
/* ★«자원» 쪽 한 벌 — 셀렉터에서 LDTR/TR 적재까지 (걷기 · 타입 · P · busy 되쓰기 ·
 * 캐시).  정본 핸들러(`do_lldt_ltr`)와 번역 코드의 겹(`jit_helper_lldt/ltr`)이
 * 같은 함수를 부른다.  FALSE = 이 층은 안 한다 (걷다 폴트 — VM 이 그 예외를 낸다).
 * 게이트(#UD · CPL)는 여기 없다. */
/* ★폴트를 «분류» 한다 (tcpuc32c `lldt_ud`/`ltr_ud`).  맨 FALSE 를 내면 겹
 *   (`jit_helper_lldt/ltr`)이 그것을 bail 로 넘겨 **VM 폴백**이 된다 — 오라클
 *   (test-mode) 에선 프리즈.  실모드 #UD 폼이 PM CPL0 드라이버에선 진짜 LLDT 가 되어 선택자
 *   0x1111 이 GDT 한계 밖 → 실리콘은 #GP(sel).  Bochs `LLDT_Ew`/`LTR_Ew` 순서: null(LTR 만
 *   #GP(0)) → TI=1 #GP(sel) → 한계 #GP(sel) → 타입 #GP(sel) → P=0 #NP(sel).  오류 코드는
 *   `sel & 0xFFFC`(RPL 을 뗀다, TI 는 남는다).  기술자 읽기의 #PF 만 맨 FALSE(VM) 로 남긴다. */
static BOOLEAN ldt_tr_load(jit_cpu_t *c, UINT16 sel, BOOLEAN is_ltr)
{
    UINT16 ec = (UINT16)(sel & 0xFFFCu);
    if ((sel & 0xFFFCu) == 0) {
        if (is_ltr)                                  { pm_fault(13, 0);  return FALSE; }  /* #GP(0) */
        c->ldtr.selector = sel;                      /* null LLDT: cache unusable */
        c->ldtr.base = 0; c->ldtr.limit = 0; c->ldtr.attrib = 0;
        g_ldttr_dirty = TRUE;
        return TRUE;
    }
    if (sel & 0x4u)                                  { pm_fault(13, ec); return FALSE; }  /* TI=1 → #GP(sel) */
    UINT32 off = sel & 0xFFF8u;
    if ((UINT64)off + 7u > (UINT64)c->gdtr.limit)    { pm_fault(13, ec); return FALSE; }  /* #GP(sel) */
    UINT32 dlin = (UINT32)(c->gdtr.base + off);
    UINT8 d[8];
    if (!read_desc8(c, dlin, d)) return FALSE;       /* #PF 는 VM 이 낸다 */
    UINT8 access = d[5], flags = d[6];
    if (access & 0x10u)                              { pm_fault(13, ec); return FALSE; }  /* S=1 → #GP(sel) */
    UINT8 type = access & 0x0Fu;
    if (is_ltr) { if (type != 0x1u && type != 0x9u)  { pm_fault(13, ec); return FALSE; } } /* avail TSS only */
    else        { if (type != 0x2u)                  { pm_fault(13, ec); return FALSE; } } /* LDT only */
    if ((access & 0x80u) == 0)                       { pm_fault(11, ec); return FALSE; }  /* P=0 → #NP(sel) */
    UINT32 base  = (UINT32)d[2] | ((UINT32)d[3] << 8) | ((UINT32)d[4] << 16) | ((UINT32)d[7] << 24);
    UINT32 limit = (UINT32)d[0] | ((UINT32)d[1] << 8) | (((UINT32)flags & 0x0Fu) << 16);
    if (flags & 0x80u) limit = (limit << 12) | 0xFFFu;        /* G=1: page granular */
    UINT32 fsh = seg_attrib_flag_shift();
    if (is_ltr) {
        access |= 0x02u;                             /* busy in the cache... */
        if (!(d[5] & 0x02u))                         /* ...and in the GDT itself */
            write_desc_byte(c, dlin, 5u, (UINT8)(d[5] | 0x02u));
    }
    vm_seg_t *t = is_ltr ? &c->tr : &c->ldtr;
    t->selector = sel;
    t->base     = base;
    t->limit    = limit;
    t->attrib   = (UINT16)access | (UINT16)((UINT32)(flags >> 4) << fsh);
    g_ldttr_dirty = TRUE;
    return TRUE;
}
/* ★LLDT/LTR — 번역 코드의 겹.  게이트(#UD · #GP(0))는 방출 코드가 앞에서 했다. */
JIT_ABI BOOLEAN jit_helper_lldt(jit_cpu_t *c, UINT64 sel, UINT32 w) { (void)w; return ldt_tr_load(c, (UINT16)sel, FALSE); }
JIT_ABI BOOLEAN jit_helper_ltr (jit_cpu_t *c, UINT64 sel, UINT32 w) { (void)w; return ldt_tr_load(c, (UINT16)sel, TRUE);  }

/* ---- PM descriptor-QUERY instructions (LAR/LSL/VERR/VERW/ARPL) ----------
 * Bochs protect_ctrl.cc LAR_GvEw/LSL_GvEw/VERR_Ew/VERW_Ew/ARPL_EwGw.  These
 * never fault on a bad selector — visibility/type failures just CLEAR ZF (the
 * only flag any of them touches); the destination register is written ONLY on
 * success.  Real/V86 mode #UDs → conservative fallback.  The tcpupm16 oracle
 * sweeps all 256 access bytes × 4 RPLs through these. */

/* Bounds-checked descriptor fetch (Bochs fetch_raw_descriptor2): FALSE = not
 * visible (out of table limit / unusable LDTR) → the caller clears ZF.  An
 * xlate failure (paged-out table) would be a #PF on real HW — the caller
 * falls back for that, signalled via *xfail. */
static BOOLEAN pm_query_fetch(jit_cpu_t *c, UINT16 sel, UINT8 d[8], BOOLEAN *xfail)
{
    *xfail = FALSE;
    UINT64 tbl_base; UINT32 tbl_limit;
    if ((sel >> 2) & 1u) {
        if ((c->ldtr.attrib & 0x80u) == 0) return FALSE;    /* unusable LDTR */
        tbl_base = c->ldtr.base; tbl_limit = c->ldtr.limit;
    } else {
        tbl_base = c->gdtr.base; tbl_limit = c->gdtr.limit;
    }
    UINT32 off = sel & 0xFFF8u;
    if ((UINT64)off + 7u > (UINT64)tbl_limit)  return FALSE;
    if (!read_desc8(c, (UINT32)(tbl_base + off), d)) { *xfail = TRUE; return FALSE; }
    return TRUE;
}

static void set_zf(jit_cpu_t *c, BOOLEAN z)
{
    if (z) c->rflags |= RFLAGS_ZF; else c->rflags &= ~(UINT64)RFLAGS_ZF;
}

/* LAR/LSL Gv,Ew — shared skeleton; `is_lsl` picks the accept-set + result. */
/* ★«질의» 한 벌 — ZF 를 c->rflags 에 쓰고, ZF=1 이면 `*out` 에 값 (오퍼랜드 폭으로 자른
 * 것).  정본 핸들러(`do_lar_lsl`)와 번역 코드의 겹(`jit_helper_lar/lsl`)이 같은
 * 함수를 부른다.  FALSE = 기술자 읽기가 #PF 라 이 층은 손을 뗀다 (VM 이 낸다). */
static BOOLEAN lar_lsl_query(jit_cpu_t *c, UINT16 sel, UINT8 opw, BOOLEAN is_lsl, UINT64 *out)
{
    UINT8 d[8]; BOOLEAN xfail;
    BOOLEAN ok = FALSE;
    UINT32 result = 0;
    if ((sel & 0xFFFCu) != 0 && pm_query_fetch(c, sel, d, &xfail)) {
        UINT8 access = d[5], flags = d[6];
        UINT8 type   = access & 0x0Fu;
        UINT8 dpl    = (access >> 5) & 3u;
        UINT8 rpl    = sel & 3u;
        BOOLEAN priv_ok = (dpl >= c->cpl && dpl >= rpl);
        if (access & 0x10u) {                              /* S=1 code/data */
            BOOLEAN conf = (type & 0x0Cu) == 0x0Cu;        /* conforming code */
            if (is_lsl) ok = conf ? TRUE : priv_ok;        /* LSL: conf ignores DPL */
            else        ok = conf ? TRUE : priv_ok;        /* LAR: same rule */
        } else {                                           /* system/gate */
            /* accept sets (Bochs/SDM): LAR = 1,2,3,4,5,9,B,C; LSL = 1,2,3,9,B */
            static const UINT16 lar_mask = (1u<<1)|(1u<<2)|(1u<<3)|(1u<<4)|(1u<<5)|(1u<<9)|(1u<<0xB)|(1u<<0xC);
            static const UINT16 lsl_mask = (1u<<1)|(1u<<2)|(1u<<3)|(1u<<9)|(1u<<0xB);
            UINT16 m = is_lsl ? lsl_mask : lar_mask;
            ok = ((m >> type) & 1u) && priv_ok;
        }
        if (ok) {
            if (is_lsl) {
                UINT32 lim = (UINT32)d[0] | ((UINT32)d[1] << 8) | (((UINT32)flags & 0x0Fu) << 16);
                if (flags & 0x80u) lim = (lim << 12) | 0xFFFu;
                result = lim;
            } else {
                /* dword2 & 0x00ffff00 = flags byte (<<16) | access byte (<<8) */
                result = ((UINT32)flags << 16) | ((UINT32)access << 8);
                if (opw != 4) result &= 0xFF00u;           /* 16-bit: access<<8 only */
            }
        }
    } else if (xfail) return FALSE;                        /* descriptor read would #PF */
    set_zf(c, ok);
    *out = (opw == 4) ? (UINT64)result : (UINT64)(UINT16)result;
    return TRUE;
}
/* ★LAR/LSL — 번역 코드의 겹.  «얼굴» 규약: 반환값은 물러남(BOOLEAN)이고 값은
 * `g_dsl_res2[0]` 에 둔다 (AAM·x87stcw 의 그 자리).  ZF 는 c->rflags 에 직접. */
extern UINT64 g_dsl_res2[2];
JIT_ABI BOOLEAN jit_helper_lar(jit_cpu_t *c, UINT64 sel, UINT32 w) { return lar_lsl_query(c, (UINT16)sel, (UINT8)w, FALSE, &g_dsl_res2[0]); }
JIT_ABI BOOLEAN jit_helper_lsl(jit_cpu_t *c, UINT64 sel, UINT32 w) { return lar_lsl_query(c, (UINT16)sel, (UINT8)w, TRUE,  &g_dsl_res2[0]); }

/* VERR/VERW Ew — segment readable/writable at CPL/RPL?  ZF only. */
/* ★«질의» 한 벌 — ZF 만 낸다.  정본 핸들러와 번역 코드의 겹(`jit_helper_verr/verw`)이
 * 같은 함수를 부른다.  FALSE = 기술자 읽기가 #PF (VM 이 낸다). */
static BOOLEAN verr_verw_query(jit_cpu_t *c, UINT16 sel, BOOLEAN is_w)
{
    UINT8 d[8]; BOOLEAN xfail;
    BOOLEAN ok = FALSE;
    if ((sel & 0xFFFCu) != 0 && pm_query_fetch(c, sel, d, &xfail)) {
        UINT8 access = d[5];
        UINT8 type   = access & 0x0Fu;
        UINT8 dpl    = (access >> 5) & 3u;
        UINT8 rpl    = sel & 3u;
        BOOLEAN priv_ok = (dpl >= c->cpl && dpl >= rpl);
        if (access & 0x10u) {                              /* S=1 only */
            if (type & 0x8u) {                             /* code segment */
                if (is_w)                  ok = FALSE;     /* VERW: code never writable */
                else if (!(type & 0x2u))   ok = FALSE;     /* exec-only: not readable */
                else if (type & 0x4u)      ok = TRUE;      /* readable conforming: DPL ignored */
                else                       ok = priv_ok;   /* readable non-conforming */
            } else {                                       /* data segment */
                if (is_w && !(type & 0x2u)) ok = FALSE;    /* VERW needs W=1 */
                else                        ok = priv_ok;
            }
        }
    } else if (xfail) return FALSE;
    set_zf(c, ok);
    return TRUE;
}
JIT_ABI BOOLEAN jit_helper_verr(jit_cpu_t *c, UINT64 sel, UINT32 w) { (void)w; return verr_verw_query(c, (UINT16)sel, FALSE); }
JIT_ABI BOOLEAN jit_helper_verw(jit_cpu_t *c, UINT64 sel, UINT32 w) { (void)w; return verr_verw_query(c, (UINT16)sel, TRUE);  }

/* INVLPG m — flush the TLB entry for the operand's page.  The JIT
 * holds no TLB (xlate/xlate_data walk the guest tables every access), so it is
 * a no-op that just advances RIP.  The memory operand is NOT dereferenced
 * (INVLPG takes an address, not a value — it never #PFs on it), so we skip
 * lmem_ea entirely.  V86 / PM CPL>0 → #GP(0) in-jit (rare; INVLPG is ring-0). */
/* ★INVLPG 의 겹.  게이트(CPL0)는 방출 코드가 앞에서 했고, 선형 주소는 레시피 13(`lin_addr`)으로
 *   세워 넘긴다 (세그 base + EA — 접근 · 한계 검사 없음).  그 페이지만 버린다 (§invlpg-lin). */
JIT_ABI UINT64 jit_helper_invlpg(jit_cpu_t *c, UINT32 lin, UINT32 w)
{ (void)w; tlb_invlpg_page(lin, (BOOLEAN)(((c->cr4 >> 4) | (c->cr4 >> 5)) & 1u)); return 0; }   /* large pages: PSE · PAE (§pae-jit) */




/* RSM — resume from SMM.  On the KVM pivot the hardware VM never surfaces an RSM
 * exit (KVM_SMI runs SMM in-kernel), so a guest that ENTERED SMM under the
 * JIT (smm_enter took the software path because jit_is_executing())
 * must also LEAVE it here: smm_rsm() restores the pre-SMI state into the live
 * register file through c->hv->ops (= jit_ops → this c) and brings the SMRAM
 * overlay down.  It sets the resume CS:EIP itself, so do NOT advance_rip.
 * RSM outside SMM is #UD (mirrors vcpu.c VM_EXIT_RSM).  The restore reloads
 * CR0/CR3 and the segment/mode state and may have remapped the 0xA0000 window,
 * so flush the decode cache + soft-TLB before fetching the resumed instruction
 * (same discipline as jit_snapshot_sync_in's state reload). */
static step_res_t ih_rsm(jit_cpu_t *c, UINT8 ilen, UINT8 mode)
{
    (void)ilen; (void)mode;
    if (!smm_rsm()) {                       /* not in SMM → #UD(0) */
        pm_fault(6, 0);
        return pm_deliver_fault(c->hv, c);
    }
    dcache_flush();
    tlb_flush_all();
    return STEP_OK;
}

/* ── SYSENTER (0F 34) · SYSEXIT (0F 35) — C3 (DESIGN-P4-CLASS §5.2).  SDM vol 2B «SYSENTER/SYSEXIT — Operation»
 *   (32 비트 부품 · 롱 모드 없음).  셀렉터는 IA32_SYSENTER_CS (MSR 174h) 에서 나오고 서술자는 «읽지 않는다» — 숨은 캐시를
 *   고정 평면 값으로 싣는다 (CS = 0 · 4 GB · 형 11 · D · G / SS = 0 · 4 GB · 형 3 · B · G):
 *     SYSENTER: CR0.PE = 0 · CS[15:2] = 0 → #GP(0).  VM · IF · RF ← 0 · CS = CS_MSR & FFFC (DPL 0) · SS = CS + 8 ·
 *               ESP = MSR 175h · EIP = MSR 176h · CPL 0.  (V86 에서도 된다 — VM 을 지운다.)
 *     SYSEXIT:  위 둘 + CPL ≠ 0 → #GP(0).  CS = (CS_MSR + 16) | 3 · SS = (CS_MSR + 24) | 3 (DPL 3) · ESP = ECX · EIP = EDX ·
 *               CPL 3.  EFLAGS 는 그대로.
 *   MSR 은 RDMSR 과 같은 길로 읽는다 (JIT 의 사본 §msr-handoff → 백엔드).  못 읽으면 FALLBACK (VM 이 진다). */
static BOOLEAN sysenter_msr(jit_cpu_t *c, UINT32 idx, UINT64 *v)
{
    if (jit_msr_read(idx, v)) return TRUE;
    return (BOOLEAN)(c->hv && c->hv->ops->read_msr && c->hv->ops->read_msr(c->hv, idx, v));
}
static void sysenter_flat(vm_seg_t *s, UINT16 sel, UINT8 access)
{
    s->selector = sel;
    s->base     = 0;
    s->limit    = 0xFFFFFFFFu;
    s->attrib   = (UINT16)(access | 0xC00u);            /* access byte · D/B (10) · G (11) — VMCB 압축 꼴 */
}
static step_res_t ih_sysenter(jit_cpu_t *c, BOOLEAN exit)
{
    UINT64 cs_msr = 0, esp = 0, eip = 0;
    if (!sysenter_msr(c, 0x174u, &cs_msr)) return STEP_FALLBACK;
    const UINT16 cs = (UINT16)cs_msr;
    if (!(c->cr0 & 1u) || !(cs & 0xFFFCu) || (exit && (c->cpl != 0 || (c->rflags & RFLAGS_VM)))) {
        pm_fault(13, 0);
        return pm_deliver_fault(c->hv, c);
    }
    if (!exit) {
        if (!sysenter_msr(c, 0x175u, &esp) || !sysenter_msr(c, 0x176u, &eip)) return STEP_FALLBACK;
        c->rflags &= ~(RFLAGS_VM | RFLAGS_IF | RFLAGS_RF);
        sysenter_flat(&c->seg[VM_SEG_CS], (UINT16)(cs & 0xFFFCu), 0x9Bu);
        sysenter_flat(&c->seg[VM_SEG_SS], (UINT16)((cs + 8u) & 0xFFFCu), 0x93u);
        c->cpl = 0;
    } else {
        esp = (UINT32)c->gpr[1];                         /* ECX */
        eip = (UINT32)c->gpr[2];                         /* EDX */
        sysenter_flat(&c->seg[VM_SEG_CS], (UINT16)((cs + 16u) | 3u), 0xFBu);
        sysenter_flat(&c->seg[VM_SEG_SS], (UINT16)((cs + 24u) | 3u), 0xF3u);
        c->cpl = 3;
    }
    c->gpr[4] = (UINT32)esp;
    c->rip    = (UINT32)eip;
    jit_segfb_all(c);                                    /* CS · SS 캐시 · (SYSENTER 가 V86 을 끄면) 나머지 넷의 구간 */
    return STEP_OK;
}



/* MOV r32,CRn (0F 20) / MOV CRn,r32 (0F 22).  Privileged (CPL 0).  Only the
 * tracked CR0/CR3/CR4 are modeled (CR2 = #PF address, and any other → VM).  A
 * write that changes CR0/CR3/CR4 invalidates cached translations: flush the
 * decode cache HERE (perm-HV runs one long window, so the entry-time flush at
 * the top of jit_run won't fire until the window ends) and re-stamp
 * g_dc_last_* so that entry flush doesn't redundantly re-fire. */
/* ★«자원» 쪽 규칙 한 벌 — CR0/3/4 쓰기의 TLB 비우기 · 디코드 캐시의 마지막 CR 셋.
 * 정본 핸들러(`ih_mov_cr`)와 번역 코드의 겹(`jit_helper_wrcr`)이 **같은 함수**를
 * 부른다 ([[copy_the_rule_not_its_paraphrase]]).  권한 검사는
 * 여기 없다 (핸들러의 `priv_gp` · 방출 코드의 `cpl0_gate`).  FALSE = CR1/5+ (VM 이 진다). */
static BOOLEAN cr_store(jit_cpu_t *c, UINT8 slot, UINT32 v32)
{
    if (slot == 2) { c->cr2 = v32; return TRUE; }      /* MOV CR2, r32 — no TLB/cache impact */
    UINT64 *cr = (slot == 0) ? &c->cr0 : (slot == 3) ? &c->cr3
               : (slot == 4) ? &c->cr4 : NULL;
    if (!cr) return FALSE;
    /* MOV CR3 ALWAYS flushes the (non-global) TLB on real HW — even writing
     * the SAME value (the canonical "reload CR3 to flush" idiom a memory
     * manager uses after rewriting page tables; SR/JemmEx does this after the
     * self-overlapping-stack remap, and a value-gated flush would leave the
     * stale mapping live → wrong data → wild pointer).  CR0/CR4 only matter
     * when a translation-relevant bit actually changes, so those stay gated. */
    if (slot == 3) { if ((UINT64)v32 == *cr) tlb_cr3_reload(); else tlb_cr3_switch((UINT32)*cr, v32); }   /* §ptw — 같은 값이면 바뀐 것만 · §win-ctx — 바뀌면 맥락 창 */
    if (slot == 0) c->jit_mode_dirty = 1u;   /* §mode-word — PE/PG/AM */
    if (*cr != (UINT64)v32) {
        UINT64 old = *cr;
        *cr = v32;
        if (slot == 0 && ((old ^ (UINT64)v32) & 1u)) jit_segfb_all(c);   /* §seg-real — 구간 규칙이 PE 에 갈린다 */
#ifdef JIT_MISSSTAT
        if (slot == 0) g_flush_cr0++; else if (slot == 3) g_flush_cr3++; else g_flush_cr4++;
#endif
        /* Physical-keyed decode cache: a CR0.PG / CR3 / CR4 remap changes
         * linear->physical but NOT the cached PHYSICAL decodes, so it never
         * stales the dcache — only the soft TLB.  (PE/PG aren't key bits; the
         * key is the physical address.)  So: TLB flush on a translation change,
         * never a dcache flush here. */
        if (slot == 0) {
            tlb_set_wp((v32 >> 16) & 1u);                                /* §tlb-tags */
            if ((old ^ (UINT64)v32) & ((1u << 31) | (1u << 16))) tlb_flush_xlate();   /* PG 또는 WP 토글 (§tlb-tags: 태그가 WP 를 접었다) */
        } else if (slot == 4) {
            /* ★§pge-reload (12-06) — PGE 만 토글 = 전역 TLB 비우기 (Linux `__native_flush_tlb_global` · 부팅 중 ~1000 번).  G 비트는 구현하지
             *   않았고 (전역 항목이 없다) §ptw 가 페이지 표 쓰기를 다 보므로 «바뀐 것만» 치르는 같은 값 CR3 와 게스트가 구별 못 한다 —
             *   `tlb_cr3_reload` (§ptw 를 못 믿으면 거기서 통째로).  다른 비트 (PAE · PSE · …) 가 같이 바뀌면 예전처럼 통째로. */
            if (((old ^ (UINT64)v32) & ~0x80ull) == 0) tlb_cr3_reload();
            else tlb_flush_xlate();                 /* CR4 remap → TLB only (CR3 는 위에서 — §win-ctx) */
        }
        g_dc_last_cr0 = c->cr0; g_dc_last_cr3 = c->cr3; g_dc_last_cr4 = c->cr4;
        mmu_note_mode(c);                                                /* §pae-jit */
    }
    return TRUE;
}
/* ★MOV CRn — 번역 코드의 겹.  방출 코드가 권한(`cpl0_gate`)·원천 읽기를 끝냈고 CR 번호를
 * 상수로 넘긴다 (0/2/3/4 뿐이라 실패가 없다).  `w` 는 안 읽는다 (서명 맞춤). */
JIT_ABI UINT64 jit_helper_wrcr(jit_cpu_t *c, UINT64 n, UINT64 v, UINT32 w)
{ (void)w; (void)cr_store(c, (UINT8)n, (UINT32)v); return 0; }



/* MOV r32,DRn (0F 21) / MOV DRn,r32 (0F 23) — debug register access.  Privileged:
 * CPL 0 only (#GP(0) at CPL>0 / V86 → #GP(0) in-jit).  DR0-3 are a backend-neutral guest
 * shadow (c->hv->dr[]; neither VMCB nor VMCS holds them, and physical DR0-3 belong to
 * the host breakpoint infra), so a value written in jit survives jit<->VM
 * transitions.  DR6/DR7 use the VM's storage (vcpu ops) so they stay coherent with
 * the VM path.  DR4/DR5 alias DR6/DR7 unless CR4.DE=1 (→ #UD via VM).  Hardware
 * breakpoint *triggering* is not modeled — values are stored/returned for read-back
 * fidelity (save/restore, anti-debug).  DR6/DR7 writes are masked to architectural
 * bits (Bochs) so an out-of-range value cannot fail VMENTRY consistency. */
/* ★«자원» 쪽 한 벌 — DR 번호의 별칭(DR4/5 → DR6/7, CR4.DE 면 #UD → FALSE) · 저장소
 * (DR0-3 그림자 · DR6/7 은 VM 의 것) · 마스크.  정본 핸들러(`ih_mov_dr`)와 번역 코드의 겹
 * (`jit_helper_rddr/wrdr`)이 같은 함수를 부른다.  권한 검사는 여기 없다. */
static BOOLEAN dr_alias(jit_cpu_t *c, UINT8 *n)
{
    if (*n == 4 || *n == 5) {                          /* DR4/5 alias DR6/7 unless CR4.DE */
        if (c->cr4 & 0x8u) return FALSE;               /* CR4.DE=1 → #UD via VM */
        *n = (UINT8)(*n + 2);
    }
    return TRUE;
}
static BOOLEAN dr_read(jit_cpu_t *c, UINT8 n, UINT64 *out)
{
    if (!dr_alias(c, &n)) return FALSE;
    *out = (n <= 3) ? c->hv->dr[n] : (n == 6) ? vcpu_dr6(c->hv) : vcpu_dr7(c->hv);
    return TRUE;
}
static BOOLEAN dr_write(jit_cpu_t *c, UINT8 n, UINT32 v32)
{
    if (!dr_alias(c, &n)) return FALSE;
    if (n <= 3)        c->hv->dr[n] = v32;
    else if (n == 6)   vcpu_set_dr6(c->hv, (v32 & 0x0000E00Fu) | 0xFFFF0FF0u);
    /* DR7 keep-mask: Bochs (crregs.cc) keeps reserved bit 11 (0xFFFF2FFF); the AMD
     * silicon the HV oracle runs on clears it.  Under no-undefined, drop bit 11 too
     * (0xFFFF27FF) so the read-back matches the HV — an implementation-defined bit,
     * not a Bochs-vs-AMD bug to hard-code one way. */
    else               vcpu_set_dr7(c->hv, (v32 & (jit_no_undefined() ? 0xFFFF27FFu
                                                                     : 0xFFFF2FFFu)) | 0x00000400u);
    return TRUE;
}
extern UINT64 g_dsl_res2[2];
JIT_ABI BOOLEAN jit_helper_rddr(jit_cpu_t *c, UINT64 n, UINT32 w) { (void)w; return dr_read(c, (UINT8)n, &g_dsl_res2[0]); }
JIT_ABI BOOLEAN jit_helper_wrdr(jit_cpu_t *c, UINT64 n, UINT64 v, UINT32 w) { (void)w; return dr_write(c, (UINT8)n, (UINT32)v); }



/* String ops (B/W/D) + REP/REPE/REPNE.  real-mode / V86 / true PM, 16- and
 * 32-bit address size.  The linear address is c->seg[].base + (E)SI/(E)DI — the
 * descriptor base works in PM exactly as the shifted base does in real mode —
 * and xlate() handles paging; no segment-limit check, consistent with lmem_ea
 * (an out-of-bounds access the VM would #GP is the same unmodeled edge there).
 * e->rep carries the prefix class; the SI operand's lowered seg_idx carries any
 * source override.  Dword variants (MOVSD/… = B/W's esz=4 sibling, Bochs
 * cpu/string.cc *SD) share the frame; jit_scalar_entry's operand-shape gate keeps
 * the same-mnemonic SSE2 MOVSD/CMPSD out of here.
 *
 * BATCHING: a REP runs its WHOLE iteration count in this single call, not one
 * element per call.  The 1-element model made every REP iteration a JIT block-
 * breaker (REP is Zydis-only → each element = one failed block-build + one
 * fallback step); Chkdsk's MOVS/CMPS/STOS were ~35% of all JIT lookups for
 * exactly this reason.  Interruptibility is preserved EXACTLY as before: a new
 * deliverable-IRQ edge (IF=1 + the lock-free PIC dirty flag — the same signal
 * the §2.5 boundary arms irq_armed on) stops the loop with RIP still on the
 * instruction and CX/SI/DI/flags at the completed-element boundary, so the
 * boundary delivers the IRQ and the REP resumes (restartable, Bochs
 * cpu/string.cc).  A str_probe failure (page-not-present / device byte under the
 * differential / spanning) commits the elements already done and falls back so
 * the VM does the faulting element + the rest.  The oracle and single-step paths
 * (verify / markverify / TF) run exactly one element per call so the jit-vs-HV
 * differential and the TF #DB land per element like the CPU. */
/* op = STR_* (mnemonic-determined, baked per leaf wrapper); esz = element width
 * (also baked); rep = the REP/REPE/REPNE prefix (0 = none).  ops[0]/op1 are the (≤2)
 * lowered mem operands — the SI-segment override and the address size ride them. */
/* ================================================================== */
/* §str-run — REP MOVS/STOS 의 «페이지 런» 벌크 경로                    */
/*                                                                     */
/* 원소 경로는 원소마다 주소변환 2회 + MMIO 판정 2회 + 정렬검사 2회 +  */
/* A/D 갱신 + wwatch + guest_pages 조회를 다시 한다.  한 «페이지» 안에서 */
/* 이 중 무엇도 값이 바뀌지 않는데도 그렇다 — 그래서 워드 하나 옮기는   */
/* 데 호스트 250 사이클쯤 든다(실측 2026-08-24, BENCH.COM repmov 국면:  */
/* 78.6M 원소 / 5.84 s = 74 ns/원소, 같은 워크로드에서 86Box 는 2.86 s).*/
/* 아키텍처적으로 «명령 하나가 N 원소» 인 일을 N 개의 독립 연산으로     */
/* 다루는 것이 원인이지, 개별 검사가 비싼 게 아니다(MMIO 판정은 이미    */
/* 페이지 비트맵으로 O(1) 이다 — mmio.c §pre-filter).                   */
/*                                                                     */
/* ★★위 수치는 «이 경로를 만들게 한 동기» 이지 현재 상태가 아니다       */
/* (2026-09-11 갱신).  그 뒤 이 벌크 경로가 들어왔고, 같은 BENCH.COM    */
/* **p6 repmov 국면이 5.84 s → 0.2 s 미만**이다 (tools/bench-time.sh    */
/* 1 판 · prun · 해상도 0.2 s · 합계 19.65 s · `[BENCH] sink=f3d9e4cc`  */
/* 로 국면이 실제로 돈 것을 확인).  86Box 축은 이번에 안 쟀다 — 그쪽    */
/* 2.86 s 도 같은 이유로 낡았을 수 있으니 인용 전에 다시 재라.          */
/* ★동기는 남기고 현재값을 덧붙인다: 지우면 «왜 만들었나» 가 사라지고,  */
/*   그대로 두면 다음 사람이 또 현재형으로 읽는다(오늘 내가 그랬다).    */
/*                                                                     */
/* 그래서 «런» 을 잡는다: CX, 소스 페이지 잔여, 목적지 페이지 잔여, 그리고 */
/* 주소크기 랩 지점 중 최솟값.  그 구간에 대해 검사를 한 번만 하고 벌크로 */
/* 옮긴다.  ★진입 조건이 하나라도 안 맞으면 **기존 원소 경로로 떨어진다** — */
/* 빠른 길은 «증명된 경우에만» 이고, 증명은 전부 런 단위로 성립하는 것들만 */
/* 쓴다:                                                               */
/*   · 런이 한 페이지 안이다        → 변환·권한·MMIO 판정이 런 전체에 유효 */
/*   · stride == esz               → 정렬(#AC)이 런 전체에 균일 (원 주석의 */
/*                                    「Element stride == esz」 근거 그대로) */
/*   · 양끝이 RAM(!mmio, !split)   → 장치 메모리는 부작용이 있어 접으면 안 됨 */
/*   · GPA 구간이 겹치지 않는다     → 겹치는 전방복사는 memcpy 와 의미가 다름 */
/*                                    (하드웨어는 바이트 전파, memmove 아님) */
/*   · wwatch 창 밖 · 디버그 워치 꺼짐 → 원소마다 부르던 훅을 생략해도 됨   */
/*   · DF=0                        → 역방향은 런 산술이 달라 기존 경로에 맡김 */
/*                                                                     */
/* 정확성 계약은 유지된다: #PF 는 str_probe 가 런 «시작» 에서 판정하고   */
/* 실패하면 원소 경로로 떨어져 그 원소에서 폴트한다.  IRQ 재개는 런 단위로 */
/* CX/SI/DI 를 커밋하므로 여전히 원소 경계다(런 ≤ 한 페이지 = 최대 4 KB). */
/* ================================================================== */
static int str_run_dbg_off(void)
{
    static int v = -1;
    if (v < 0) {
        const char *b = getenv("VRAM_WATCH");   /* 기록기가 무장되면 원소 경로만 (런은 기록기를 지나지 않는다) */
        v = !(b && *b) ? 1 : 0;
    }
    return v;
}

/* GPA → 호스트 포인터.  런이 한 페이지 안이라는 것이 곧 «이 포인터가 런 전체에
 * 유효하다» 는 뜻이다.  RAM 판정은 mem_write* 와 **같은 술어**(gpa_in_ram)를 쓴다 —
 * 다른 술어를 쓰면 himap(RAM 밖 NPT 매핑)로 가야 할 접근을 조용히 삼킨다. */

static UINT8 *str_run_host(UINT32 gpa, UINT32 len, BOOLEAN wr)
{
    /* §str-himap — RAM 밖 NPT 매핑(페이서 끈 판의 VBE LFB · 고위 별칭)은 원소 경로가 guest_himap_write/read 로
     *   그 백킹에 그대로 쓰고 읽는다.  같은 술어로 호스트 포인터를 받으면 런도 같은 동작이다 — 전에는 NULL 이라
     *   LFB 로 가는 REP MOVS 가 원소마다 런 시도 → 실패 → 범위 표 탐색을 했다 (Win95 DIBENG 줄 복사 ~11 MB/s, 11-09). */
    if (!gpa_in_ram(gpa, len)) return guest_himap_host(gpa, len, wr ? GUEST_PERM_W : GUEST_PERM_R);
    if (!guest_pages) return NULL;
    UINT8 *pg = guest_pages[gpa >> GUEST_PAGE_SHIFT];
    return pg ? pg + (gpa & 0xFFFu) : NULL;
}

/* ★벌크는 mem_write* 를 «거치지 않는다» — 그 인라인이 값 저장 말고도 하던 일을
 * 런 단위로 갚아야 한다.  안 갚으면 조용히 깨진다:
 *   · dc_note_write  — 디코드/번역 캐시 무효화.  128 B 라인 단위라 런이 걸친
 *     라인을 전부 찍는다.  ★이걸 빠뜨려서 부트로더가 rep movs 로 커널을 옮긴 뒤
 *     낡은 번역이 실행됐고, 게스트가 IRQ0 ISR 에서 얼어붙었다(실측 2026-08-24).
 *   · vgatr_note_write — VGA 활동 기록기.  이 «깔때기» 가 아퍼처 트랩 대신 쓰는
 *     관측점이라, 건너뛰면 VRAM 쓰기가 기록에서 사라진다. */
/* §str-run-stat — 「그 경로가 실제로 발화했나」.  오라클이 통과해도 fast path 가
 * 한 번도 안 탔으면 그 통과는 이 변경에 대한 증거가 아니다
 * ([[feedback_my_own_verifier_passing_is_not_the_rung]]).  카운터는 항상 세고
 * (더하기 둘), 찍는 것은 JIT_STATS=fire — 10 의 거듭제곱마다 (포트 쪽 §dsl-strio 와 같은 모양). */
static UINT64 g_str_run_n, g_str_run_elems;
static void str_run_stat_tick(UINT64 n)
{
    UINT64 r = ++g_str_run_n, p10 = 1;
    g_str_run_elems += n;
    while (p10 < r) p10 *= 10;
    if (p10 == r && jit_stats_fire_on())
        serial_printf("[jit] §str-run: 메모리 런 «실행» %lu (원소 %lu)\n",
                      (unsigned long)r, (unsigned long)g_str_run_elems);
}

static void str_run_note(UINT32 gpa, UINT32 len)
{
    vgatr_note_write(gpa, len);
    dc_note_write(gpa, len);                           /* 런 전체를 한 번에 (§smc-guard · §pte-watch) */
    /* ★런이 지금 도는 블록의 바이트를 덮었다 — 표식 (그 런 명령 끝의 레시피 2 가 k 로 나가고 C 가 k+1). */
    if (jit_write_hits_cur_block(gpa, len)) jit_selfmod_mark();
}

/* ── ★★«해결된 런» = 토큰 ──────────────────────────────
 *
 * 「연속한 원소 몇 개를 **지금 안전하게** 접을 수 있나」를 묻고, 그 답을 값으로
 * 돌려준다.  ★★`count` 가 **요청보다 짧을 수 있고 그게 계약이다**: 페이지 경계 ·
 * 주소 크기 랩 · 정렬 · RAM/MMIO · wwatch 를 **여기가 소유한다**.
 * ∴ 본문(DSL)은 count 가 무엇이든 n ≥ 1 이면 옳고, 「검사한 만큼만 달린다」가
 * 저자가 지킬 규율이 아니라 **따름정리**가 된다 — `stoswrap` 부류가 본문에서
 * 표현 불가능하다.
 *
 * ★조건은 `§str-run` 에서 **한 줄씩 베꼈다** (그게 정본이다).  단 하나 뺐다:
 *   「n >= 8 이면 접는다」는 **정책**이지 증명이 아니라 부르는 쪽에 남는다.
 * ★`str_run_host` 와 같은 술어를 쓴다 (`gpa_in_ram`) — 다른 술어를 쓰면 himap 으로
 *   가야 할 접근을 조용히 삼킨다. */
typedef struct {
    UINT8 *host;      /* 런 전체에 유효한 호스트 포인터 (한 페이지 안이므로) */
    UINT32 gpa;
    UINT64 count;     /* ★실제로 해결한 원소 수 — 요청보다 짧을 수 있다 */
    BOOLEAN mmio;     /* ★장치 런 — 호스트 포인터가 «없다» (아래 §탈출) */
} str_tok_t;

/* ★★§탈출 — 「해결됐지만 실행 중에 물러설 수 있다」.
 *
 * 장치 런(MMIO 목적지)은 **해결 시점에 수락 여부가 안 정해진다**: `mmio_try_write_bulk`
 * 는 「전부 아니면 전무」로 거절할 수 있다(mmio.h §mmio-bulk).  그렇다고 토큰이 될 수
 * 없는 것은 아니다 — 이 엔진에는 **폴트가 아닌 라이브 탈출**이 이미 있다(SMC 지연
 * bail · IN/OUT side-exit).  같은 모양을 쓴다: 거절하면 `STEP_FALLBACK` 으로 물러서고
 * 루프가 원소 경로로 간다.  ★그게 안전한 이유는 **계약이 「거절이면 아무것도 안
 * 쓰였다」** 이기 때문이고, 전진·CX 갱신은 전송 «뒤» 에 있어 아직 일어나지 않았다. */
/* §strtok-why (JIT_STATS=mem) — str_token 이 런을 못 만든 까닭별 수 (0 = 만듦).  원소 경로로 떨어진 rep 의 «왜». */
UINT64 g_strtok_why[11]; UINT32 g_strtok_last_gpa;
#define STF(k_) do { g_strtok_why[(k_)]++; return FALSE; } while (0)
static BOOLEAN str_token(jit_cpu_t *c, UINT8 seg, UINT32 lin, UINT32 esz, BOOLEAN wr,
                         UINT64 want, UINT64 ix, UINT64 amask,
                         BOOLEAN allow_mmio, str_tok_t *t)
{
    str_ref_t fw;
    UINT64 n = want, nd, slo, shi;
    t->host = (UINT8 *)0; t->gpa = 0; t->count = 0; t->mmio = FALSE;
    if (!want) return FALSE;
    if (!str_run_dbg_off()) STF(1);      /* 진단 노브 — 원소 경로로 */
    if (!g_wwatch_ready)    STF(2);
    /* §strtok-shift (12-10 · 대조 벤치 J2) — esz 는 1·2·4·8 뿐: 나눗셈 셋이 TopBench JIT 판 vCPU 시간의 ~12 % 였다 (64 비트 div) */
    const unsigned es = (unsigned)__builtin_ctz(esz);
    nd = (UINT64)(0x1000u - (lin & 0xFFFu)) >> es;              /* 페이지 잔여     */
    if (nd < n) n = nd;
    if (((amask + 1 - ix) >> es) < n) n = (amask + 1 - ix) >> es; /* 주소크기 랩까지 */
    /* §seg-real — 세그먼트 한계까지 (모든 모드).  첫 원소가 밖이면 원소 경로로 — 거기 게이트가 폴트를 낸다. */
    jit_seg_bounds(c, seg, wr, &slo, &shi);
    if (ix < slo || ix + esz - 1u > shi) STF(3);
    if (((shi - ix + 1u) >> es) < n) n = (shi - ix + 1u) >> es;
    if (!n) STF(4);
    if (ac_misaligned(c, lin, esz)) STF(5);   /* 정렬이 런 전체에 균일해야 */
    if (!str_probe(c, lin, esz, wr, &fw) || fw.split) STF(6);
    if (fw.mmio && !allow_mmio) STF(7);
    if (g_wwatch_hi != 0 &&
        !((lin + n * esz <= g_wwatch_lo) || (lin >= g_wwatch_hi))) STF(8);
    if (wr && pwatch_in(fw.gpa, (UINT32)(n * esz))) STF(9);   /* §pwatch — 물리 창과 겹치면 원소 경로(mem_write*)로 */
    if (fw.mmio) {
        t->mmio = TRUE;                    /* 호스트 포인터가 없다 — §탈출 참조 */
    } else {
        t->host = str_run_host(fw.gpa, (UINT32)(n * esz), wr);
        if (!t->host) { g_strtok_last_gpa = fw.gpa; STF(10); }
    }
    t->gpa = fw.gpa; t->count = n;
    str_touch_ad(c, lin, wr);                  /* 페이지 단위 A/D — 런 시작에서 */
    g_strtok_why[0]++;
    return TRUE;
}

/* ★★«저 런에 맞춘» 런 (S7b) — 길이가 저것 이하이고 **겹치지 않는다**.
 * ★겹침이 왜 여기 사는가: 하드웨어는 원소마다 바이트를 «전파» 하고 벌크는 원본을
 *   읽는다.  ∴ 겹치면 원소 순서가 관측되고 런이 **애초에 성립하지 않는다**.
 *   그 판정은 해결된 GPA 로만 할 수 있으므로 생성자의 것이다 (정본도 같은 자리에서
 *   같은 술어로 본다 — `§str-run` 의 「겹치면 의미가 다르다」). */
static BOOLEAN str_token_against(jit_cpu_t *c, UINT8 seg, UINT32 lin, UINT32 esz, BOOLEAN wr,
                                 const str_tok_t *other, UINT64 ix, UINT64 amask,
                                 BOOLEAN allow_mmio, str_tok_t *t)
{
    UINT32 len;
    if (!str_token(c, seg, lin, esz, wr, other->count, ix, amask, allow_mmio, t)) return FALSE;
    /* §dev-copy-run — 장치 원천 런은 원소 «순서대로» 읽고 쓴다 (`str_dev_copy`) — 겹쳐도 하나씩과 같다 */
    if (t->mmio) return TRUE;
    len = (UINT32)(t->count * esz);            /* 짧은 쪽이 두 구간의 길이다 */
    /* ★장치 런끼리는 겹칠 수 없다 (GPA 공간이 다르다) — 하지만 규칙을 «갈라» 두지
     *   않는다: 정본도 두 구간의 GPA 로만 본다. */
    if (!(other->gpa + len <= t->gpa || t->gpa + len <= other->gpa)) return FALSE;
    return TRUE;
}

/* ── ★★벌크 하강 — 토큰이 든 증명을 **실행 가능하게** 만든 것 ──────────
 *
 * 「한 페이지 · RAM · 연속 · 정렬 · 겹치지 않음」은 이미 토큰이 증명했다.  그러면
 * 원소를 하나씩 옮기는 것과 통째로 옮기는 것이 **관측상 같다** — ∴ 이 둘은
 * «최적화» 가 아니라 그 증명의 **따름정리**다.  (그래서 백엔드가 정당화할 것이
 * 없다: 정당화는 토큰이 이미 했다.)
 * ★모양은 정본 `§str-run` 에서 그대로 베꼈다 — 폭 1 은 memset, 2·4 는 채우기 루프.
 * ★★그리고 여기서부터 **겹침 증명이 하중을 받는다**: memcpy 는 원본을 읽으므로
 *   겹치면 하드웨어의 «전파» 와 갈린다 (겹치는/안 겹치는 변종 쌍 시험이 그 자리를 가른다). */
/* ★반환값이 **탈출**이다 — 장치가 런을 사양하면 FALSE 이고, 그때 «아무것도 쓰이지
 * 않았다»(mmio.h 의 계약).  호출자는 물러서서 원소 경로로 간다. */
/* ★장치 런의 발화·사양을 «따로» 센다 — 통과가 「이 경로를 탔다」의 증거가 되려면
 * 그 수가 0 이 아니어야 하고, 사양 수는 「탈출이 실제로 도는가」를 말한다. */
static UINT64 g_dsl_str_mmio_ok, g_dsl_str_mmio_no;
static void dsl_str_mmio_tick(BOOLEAN ok)
{
    UINT64 n = ok ? ++g_dsl_str_mmio_ok : ++g_dsl_str_mmio_no, p10 = 1;
    if (!jit_stats_fire_on()) return;                  /* §rep-cap-div — 이정표는 계측 판에서만 (런마다 10 의 거듭제곱 고리였다) */
    while (p10 < n) p10 *= 10;
    if (jit_stats_fire_on() && p10 == n)
        serial_printf("[jit] §dsl-string: 장치 런 %s %lu\n",
                      ok ? "수락" : "사양(탈출)", (UINT64)n);
}

static BOOLEAN str_tok_copy(str_tok_t *d, const str_tok_t *s, UINT32 esz, UINT64 n)
{
    if (d->mmio) {
        BOOLEAN ok = mmio_try_write_bulk(d->gpa, s->host, (UINT32)(n * esz), esz);
        dsl_str_mmio_tick(ok);
        return ok;
    }
    __builtin_memcpy(d->host, s->host, (UINT32)(n * esz));
    return TRUE;
}

/* ★★§dev-copy-run (12-11 · 대조 벤치 J2) — 장치 «원천» 의 REP MOVS.  전에는 원천이 장치면 토큰이 사양해 (§strtok-why 「mmio불허」)
 *   원소마다 `again` → 런 헬퍼 (예산 나눗셈 · 토큰 · 사양) → 원소 경로를 돌았다 — DOS TopBench 의 텍스트 VRAM 복사 (B8000) 가 JIT 판
 *   링 0 표본의 대부분이었다.  여기는 **원소 경로가 치는 장치 호출을 같은 순서로** 친다: 원소 i 읽기 (폭 esz, `region_read`) → 원소 i
 *   쓰기 (장치면 `region_write` · RAM 이면 호스트 포인터).  그래서 겹쳐도 (B8000 안의 스크롤) · 읽기가 래치를 바꿔도 하나씩과 같다.
 *   영역은 런 머리에서 한 번 고른다 — 원소 경로는 TLB 항목의 영역을 쓰고, 영역 표 · 백킹 · 권한이 바뀌는 자리는 모두 TLB 를 비운다
 *   (`mem_fast_hostptr` 머리).  그래서 원소마다 비우기 수를 보고, 바뀌었으면 그 원소까지만 하고 멈춘다 (나머지는 `again` 이 다시 푼다).
 *   반환 = 친 원소 수 (0 = 못 함 → 원소 경로, 아무것도 안 쳤다). */
extern UINT64 g_tlb_flush_n_all, g_tlb_flush_n_gpa, g_tlb_flush_n_range;
static UINT64 str_dev_copy(const str_tok_t *d, const str_tok_t *s, UINT32 esz, UINT64 n)
{
    if (esz > 4u) return 0;                                      /* 장치 원소는 ≤ 4 바이트 (§dev-m64 는 원소 경로가 쪼갠다) */
    const UINT32 len = (UINT32)(n * esz);
    void *sr = mmio_region_lookup(s->gpa);
    if (!sr || !mmio_region_spans(sr, s->gpa, len)) return 0;
    void *dr = NULL;
    if (d->mmio) { dr = mmio_region_lookup_w(d->gpa); if (!dr || !mmio_region_spans(dr, d->gpa, len)) return 0; }
    const UINT64 g0 = g_tlb_flush_n_all + g_tlb_flush_n_gpa + g_tlb_flush_n_range;
    UINT64 i;
    jit_dev_enter();
    for (i = 0; i < n; ) {
        const UINT32 off = (UINT32)(i * esz);
        const UINT32 v = mmio_region_read(sr, s->gpa + off, esz);
        if (dr) mmio_region_write(dr, d->gpa + off, esz, v);
        else if (esz == 1u) d->host[off] = (UINT8)v;                              /* 폭별 — 가변 폭 memcpy 는 라이브러리 호출이 된다 */
        else if (esz == 2u) { UINT16 x = (UINT16)v; __builtin_memcpy(d->host + off, &x, 2); }
        else                __builtin_memcpy(d->host + off, &v, 4);
        i++;
        if (g_tlb_flush_n_all + g_tlb_flush_n_gpa + g_tlb_flush_n_range != g0) break;   /* 주소 해석이 바뀌었을 수 있다 */
    }
    jit_dev_leave();
    dsl_str_mmio_tick(TRUE);
    return i;
}

static void str_tok_fill(str_tok_t *t, UINT32 esz, UINT64 n, UINT64 val)
{
    UINT64 i;
    if (esz == 1) { __builtin_memset(t->host, (int)(val & 0xFFu), (UINT32)n); return; }
    if (esz == 2) { UINT16 x = (UINT16)val;
                    for (i = 0; i < n; i++) __builtin_memcpy(t->host + i * 2u, &x, 2);
                    return; }
    { UINT32 x = (UINT32)val;
      for (i = 0; i < n; i++) __builtin_memcpy(t->host + i * 4u, &x, 4); }
}

/* ★토큰의 i 번째 원소 값 (읽기 토큰 = RAM, 호스트 포인터가 유효하다). */
static UINT64 str_tok_at(const str_tok_t *t, UINT32 esz, UINT64 i)
{
    if (esz == 1) return t->host[i];
    if (esz == 2) { UINT16 x; __builtin_memcpy(&x, t->host + i * 2u, 2); return x; }
    { UINT32 x; __builtin_memcpy(&x, t->host + i * 4u, 4); return x; }
}

/* ★★«scan» — REPE/REPNE CMPS/SCAS 의 벌크.  원소마다 `do_sub`(플래그만)를
 *   되풀이하고 ZF 조건(`cont_zf`: REPE = ZF 인 동안 계속 · REPNE = !ZF 인 동안)이 어긋난
 *   원소까지의 수를 낸다 — 그 원소의 플래그가 남으므로 하나씩 돈 것과 관측상 같다.
 *   왼쪽/오른쪽은 토큰이거나(NULL 이면) 값(SCAS 의 누산기).  n ≥ 1 이면 반환도 ≥ 1. */
static UINT64 str_tok_scan(jit_cpu_t *c, const str_tok_t *l, UINT64 lval,
                           const str_tok_t *r, UINT64 rval, UINT32 esz, UINT64 n, BOOLEAN cont_zf)
{
    /* §scan-last (12-11 · 대조 벤치 J2) — 플래그는 마지막 원소의 것만 남는다 (`do_sub` 는 플래그만 쓴다).  그래서 «같은가» 만으로 멈출
     *   원소를 찾고 `do_sub` 는 그 원소에 한 번 — 원소마다 SZP·CF·AF·OF 를 세던 것과 같은 결과다 (ZF = 너비로 자른 a == b). */
    if (!n) return 0;
    const UINT64 m = width_mask(esz);
    UINT64 i = n;                                        /* 멈춘 원소 (n = 끝까지) */
    /* §scan-fast — 멈출 원소 찾기만 바이트 비교로 (플래그는 아래에서 그 원소에 한 번 — 뜻은 원소 고리와 같다) */
    if (l && r && cont_zf) {                             /* REPE CMPS: 첫 다른 바이트의 원소 */
        const UINT8 *x = l->host, *y = r->host; const UINT64 nb = n * esz; UINT64 k = 0;
        for (; k + 8u <= nb; k += 8u) { UINT64 p, q; __builtin_memcpy(&p, x + k, 8); __builtin_memcpy(&q, y + k, 8); if (p != q) break; }
        for (; k < nb && x[k] == y[k]; k++) { }
        if (k < nb) i = k / esz;
    } else if (!l && r && esz == 1u && !cont_zf) {       /* REPNE SCASB: memchr */
        const UINT8 *hit = (const UINT8 *)__builtin_memchr(r->host, (int)(lval & 0xFFu), (size_t)n);
        if (hit) i = (UINT64)(hit - r->host);
    } else {
        for (UINT64 k = 0; k < n; k++) {
            const UINT64 a = (l ? str_tok_at(l, esz, k) : lval) & m;
            const UINT64 b = (r ? str_tok_at(r, esz, k) : rval) & m;
            if ((a == b) != cont_zf) { i = k; break; }
        }
    }
    const UINT64 j = (i < n) ? i : n - 1u;
    do_sub(c, (l ? str_tok_at(l, esz, j) : lval) & m, (r ? str_tok_at(r, esz, j) : rval) & m, esz);
    return (i < n) ? i + 1u : n;
}

/* ★«last» — REP LODS 의 벌크: 마지막 원소만 남는다 (앞 원소의 읽기는 토큰의 증명이 «폴트
 *   없음» 을 보장한다). */
static UINT64 str_tok_last(const str_tok_t *t, UINT32 esz, UINT64 n)
{
    return n ? str_tok_at(t, esz, n - 1u) : 0;
}

/* ★`mem_write*` 의 부수 작업을 «런 단위로» 갚는다 (dc 무효화 · VGA 기록기).
 * 안 갚으면 조용히 깨진다 — 부트로더가 rep movs 로 커널을 옮긴 뒤 낡은 번역이
 * 실행됐다 (§str-run 의 실측).
 * ★`n` 은 **실제로 쓴 수**다 — 쓰는 토큰의 `count` 가 아니다 (짝에서는 짧은 쪽이
 *   진실이라, 그걸로 갚으면 안 쓴 자리까지 무효화한다). */
static void str_tok_commit(str_tok_t *t, UINT32 esz, UINT64 n)
{
    /* ★장치 런은 노트를 «안» 한다 — 원소 경로의 MMIO 갈래도 vgatr/dc 노트를 하지
     *   않는다(그 둘은 `mem_write*` 안에 있고 `str_store_ref` 의 mmio 갈래는 거기로
     *   안 간다).  맞춰야 같은 동작이다 (정본 §str-run 의 그 주석 그대로). */
    if (!t->mmio) str_run_note(t->gpa, (UINT32)(n * esz));
    str_run_stat_tick(n);
}

/* ── ★★«포트 런» 의 벌크 — REP INS/OUTS 를 토큰 위에서 (2026-09-11) ─────────────
 *
 * ★«통째로» 의 근거가 memcpy 의 그것과 한 칸 다르다: 메모리 쪽은 토큰의 증명(「한
 *   페이지 · RAM · 연속 · 정렬」)이고, 포트 쪽은 하드웨어도 **원소마다 순서대로**
 *   친다 — 여기가 하는 것이 정확히 그것이다(같은 순서로 N 번 `ioport_dispatch`).
 *   ∴ 하나씩과 관측상 같다.  원소 하나의 포트 쪽은 `strio_port` **한 벌**이다
 *   (정본 루프 `do_insouts` · 원소 겹 `jit_helper_strio_*_elem` 이 같은 함수를 부른다).
 * ★장치 목적지(MMIO)는 토큰이 애초에 사양한다(`allow_mmio` = FALSE) — 그래도 한
 *   줄로 못박는다: 호스트 포인터가 없으면 벌크가 없다.
 * ★#GP(IOPL) 은 전송 «전» 에 본다 — 정본이 루프 «밖» 에서 하는 그 검사다.  걸리면
 *   「못 접었다」(FALSE)로 물러서고 **아무것도 안 쳤다** — 폴트는 정본이 낸다.
 * ★페이싱(`jit_io_pace`)·`jit_dev_enter/leave`·RAX 스크래치 규율도 정본
 *   루프의 것을 그대로 — 원소 수가 `n` 이라는 것만 다르다. */
static UINT64 strio_port(jit_cpu_t *c, UINT16 port, UINT32 esz, BOOLEAN is_in,
                         UINT64 rax_save, UINT64 val);
static BOOLEAN str_tok_port(jit_cpu_t *c, str_tok_t *t, UINT32 esz, UINT64 n,
                            BOOLEAN is_in)
{
    UINT16 port = (UINT16)(c->gpr[2] & 0xFFFFu);          /* DX — 암묵 자리 */
    UINT64 rax_save, i;
    UINT32 pace_ns; UINT64 pace_t0;
    if (t->mmio || !t->host) return FALSE;                 /* 장치 런은 없다 */
    if (io_port_gp(c, port, esz)) return FALSE;            /* #GP(0) — 전송 «전».  정본이 낸다 */
    rax_save = c->hv->ops->get_rax(c->hv);                 /* RAX = 포트 스크래치 */
    pace_ns  = ioport_pace_ns(port);
    pace_t0  = pace_ns ? tsc_rdtsc() : 0;
    jit_dev_enter();
    for (i = 0; i < n; i++) {
        UINT8 *pe = t->host + i * esz;
        if (is_in) {
            UINT64 v = strio_port(c, port, esz, TRUE, rax_save, 0);
            __builtin_memcpy(pe, &v, esz);                 /* 장치 → 자리 */
        } else {
            UINT64 v = 0;
            __builtin_memcpy(&v, pe, esz);                 /* 자리 → 장치 */
            (void)strio_port(c, port, esz, FALSE, rax_save, v);
        }
    }
    jit_dev_leave();
    c->hv->ops->set_rax(c->hv, rax_save);
    jit_io_pace(c, port, pace_t0, pace_ns, (UINT32)n);
    /* ★★**런타임** 계수기 — 「이 벌크가 **돌았다**」
     *   ([[feedback_an_emit_counter_cannot_see_a_runtime_fallback]]). */
    {   static UINT64 runs, elems;
        UINT64 r = ++runs, p10 = 1; elems += n;
        while (p10 < r) p10 *= 10;
        if (p10 == r && jit_stats_fire_on())           /* JIT_STATS=fire — 발화 이정표 */
            serial_printf("[jit] §dsl-strio: 포트 런 «실행» %lu (원소 %lu, %s)\n",
                          (unsigned long)r, (unsigned long)elems, is_in ? "INS" : "OUTS"); }
    return TRUE;
}

/* ── ★★«런» 의 겹 — 번역 코드가 부르는 «얼굴» ──────────────────────────────
 *
 * ★★규칙을 다시 적지 «않는다» — 아래 넷은 전부 바로 위의 `str_token` ·
 *   `str_token_against` · `str_tok_fill` · `str_tok_copy` · `str_tok_commit`
 *   을 부르기만 한다.  얼굴이 있는 이유는 **둘**뿐이다:
 *     ① `str_token` 은 인수가 아홉이라 SysV 여섯을 넘는다.  자리의 셋(슬롯·
 *        주소 크기·세그먼트)이 레시피 7·8 의 `strp` 포장으로 한 칸에 접힌다.
 *     ② 그 다섯은 `static` 이라 번역 코드를 내는 TU(`jit.c`)에서 안 보인다.
 * ★★`str_tok_t` 를 번역 코드에게 «보이지» 않게 둔다: 해결이 **원소 수를 값으로**
 *   돌려주므로 번역 코드는 그 구조체의 칸을 하나도 안 짚는다 (0 = 못 접었다).
 *   그래서 `jit.c` 가 아는 것은 «크기» 뿐이고, 그 크기는 아래 정적 단언이 문다.
 * ★`wflags` = 폭 | (쓰기 << 3) | (장치런 허용 << 4).  `inout`·`strio` 가 쓰는
 *   「flags = 폭 | …」 관용구와 같은 자리다. */
_Static_assert(sizeof(str_tok_t) <= 4 * sizeof(UINT64),
               "str_tok_t 가 `jit_vcpu_t.runtok` 의 한 칸(32B)을 넘는다");

/* ★★**런타임** 계수기 — «런» 이 **돌았다** 를 센다 — 이 수가 곧 «런» 의 실행 횟수다
 * ([[feedback_an_emit_counter_cannot_see_a_runtime_fallback]]). */
static UINT64 g_dsl_run_tok, g_dsl_run_ok, g_dsl_run_elems;
static void dsl_run_tok_tick(UINT64 n)
{
    UINT64 r = ++g_dsl_run_tok, p10 = 1;
    if (n) { g_dsl_run_ok++; g_dsl_run_elems += n; }
    while (p10 < r) p10 *= 10;
    if (jit_stats_fire_on() && p10 == r)
        serial_printf("[jit] §dsl-string: 조각 런 «실행» %lu (접은 것 %lu · 원소 %lu)\n",
                      (UINT64)r, (UINT64)g_dsl_run_ok, (UINT64)g_dsl_run_elems);
}

JIT_ABI UINT64 jit_helper_str_token(jit_cpu_t *c, UINT32 strp, UINT32 seg,
                            UINT32 wflags, UINT64 want, void *tok)
{
    str_tok_t *t     = (str_tok_t *)tok;
    UINT32     esz   = wflags & 7u;
    UINT64     amask = JLINK_STR_A32(strp) ? 0xFFFFFFFFull : 0xFFFFull;
    UINT64     ix    = c->gpr[JLINK_STR_SLOT(strp)] & amask;
    UINT32     lin   = (UINT32)(c->seg[seg].base + ix);
    if (!str_token(c, (UINT8)seg, lin, esz, (BOOLEAN)((wflags & 8u) != 0u), want, ix, amask,
                   (BOOLEAN)((wflags & 16u) != 0u), t)) { dsl_run_tok_tick(0); return 0; }
    dsl_run_tok_tick(t->count);
    return t->count;
}

/* ★`elems(<자리>, <토큰>)` — 「저 런에 **맞춰서**」.  길이가 저것 이하이고
 *   겹치지 않는다 (둘 다 생성자가 진다). */
JIT_ABI UINT64 jit_helper_str_token_against(jit_cpu_t *c, UINT32 strp, UINT32 seg,
                                    UINT32 wflags, const void *against, void *tok)
{
    str_tok_t *t     = (str_tok_t *)tok;
    UINT32     esz   = wflags & 7u;
    UINT64     amask = JLINK_STR_A32(strp) ? 0xFFFFFFFFull : 0xFFFFull;
    UINT64     ix    = c->gpr[JLINK_STR_SLOT(strp)] & amask;
    UINT32     lin   = (UINT32)(c->seg[seg].base + ix);
    if (!str_token_against(c, (UINT8)seg, lin, esz, (BOOLEAN)((wflags & 8u) != 0u),
                           (const str_tok_t *)against, ix, amask, FALSE, t))
        return 0;
    return t->count;
}

/* ★값을 «한 번» 읽어 채운다 — 원천이 레지스터라 런이 그것을 못 바꾼다.
 *   거절이 없다 (호스트 메모리다) — 그래도 반환형을 맞춰 두면 부르는 자리가
 *   `copy` 와 같은 모양이 된다. */
JIT_ABI BOOLEAN jit_helper_str_fill(void *tok, UINT32 wflags, UINT64 n, UINT64 val)
{
    str_tok_t *t = (str_tok_t *)tok;
    UINT32 esz = wflags & 7u;
    if (t->mmio) {
        /* ★장치 런의 fill — 값으로 채운 임시 버퍼를 «한 번의 조회» 로 넘긴다
         *   (mmio.h §mmio-bulk).  토큰은 한 페이지 안이라 4 KB 를 넘지 않는다.
         *   장치가 사양하면 FALSE = 아무것도 안 쓰였다 → 원소 경로로.
         *   실측 동기 (2026-09-20): BIOS 모드셋의 `rep stosw` 64 KB 클리어가 Cirrus
         *   트랩 창에서 원소당 1.1 µs = 3 프레임 동안 옛 VRAM 을 새 모드로 보였다
         *   (실기 PCI 카드는 1~2 ms). */
        UINT32 len = (UINT32)(n * esz);
        if (!len || len > 4096u) return FALSE;
        UINT8 buf[4096];
        if (esz == 1) __builtin_memset(buf, (int)(val & 0xFFu), len);
        else if (esz == 2) { UINT16 x = (UINT16)val; for (UINT32 i = 0; i < len; i += 2) __builtin_memcpy(buf + i, &x, 2); }
        else               { UINT32 x = (UINT32)val; for (UINT32 i = 0; i < len; i += 4) __builtin_memcpy(buf + i, &x, 4); }
        BOOLEAN ok = mmio_try_write_bulk(t->gpa, buf, len, esz);
        dsl_str_mmio_tick(ok);
        return ok;
    }
    str_tok_fill(t, esz, n, val);
    return TRUE;
}

/* ★§탈출 — 장치가 런을 사양하면 FALSE.  그때 «아무것도 쓰이지 않았다»(mmio.h 의
 *   계약)이고 전진도 아직 안 했다. */
JIT_ABI BOOLEAN jit_helper_str_copy(void *dst, const void *src, UINT32 wflags, UINT64 n)
{
    return str_tok_copy((str_tok_t *)dst, (const str_tok_t *)src, wflags & 7u, n);
}

/* ★`mem_write*` 의 부수 작업을 «런 단위로» 갚는다 (dc 무효화 · VGA 기록기). */
JIT_ABI void jit_helper_str_commit(void *tok, UINT32 wflags, UINT64 n)
{
    str_tok_commit((str_tok_t *)tok, wflags & 7u, n);
}

/* ── ★★§bulk — «측정+실행+마감» 을 한 겹으로 (movs 재설계, 2026-09-23) ──────────────
 *
 * 새 어휘 `n = bulk_run(f, elems((dst,src), cx), ±w)` 의 C 얼굴 (copy shape).  옛
 * 3 겹(str_token / str_token_against / str_tok_copy(+commit))을 **한 호출**로 접는다:
 * 번역 코드는 인자만 셋업하고 이 함수 하나를 부른 뒤 반환(used)을 받는다 (call-stub 이
 * flush/reload 를 소유).  ∴ 겹 3→1, tight-괄호도 하나로.
 *
 * ★첫 컷은 «순방향 전용» — 기존 forward 프리미티브를 그대로 순서대로 부른다(측정
 *   로직 신설 0, 동작 바이트-동일).  역방향(wflags 비트5)은 측정 앵커가 아래끝으로
 *   가야 하고 MMIO 순서가 갈려 별도 작업이라 뒤로 미룬다 — 지금은 그 비트면 거절(0)해
 *   방출 코드의 `!DF` 게이트가 원소 경로로 보낸다.
 *
 * `wflags` = esz | (wr<<3) | (devrun<<4) | (dir<<5).  `dst_strp`/`src_strp` = 슬롯·a32·
 * (dst 는 seg 도).  `src_seg` = src 세그먼트 값(오버라이드 — 문 A).  `cx` = 최대 개수.
 * 반환 = 실제 접은 수(0 = 못 접음 → 원소 경로). */
/* ★§pacer §5.2 — REP 런의 원소 비용: 런이 «실제로 돈 수» n 이 정해지는 여기서 n × 반복 비용.  (원소 경로 — n = 0 으로 돌아가
 *   하나를 가는 길 — 은 그 명령의 정적 비용과 `again` 재진입으로만 센다.) */
/* ★§pacer — 런 헬퍼가 0 을 돌려주면(장치가 사양 · 토큰 거절) 번역 코드는 원소 «하나» 를 원소 경로로 간다.  그 원소의 반복 비용은
 *   여기서 낸다 — `again` 이 경계로 나가면 REP 는 «미완» 이라 그 명령 몫이 안 셈해지고, 원소 경로는 따로 청구하는
 *   자리가 없다 (실측 2026-10-10: SeaBIOS 의 ROM→RAM `rep movsb` 180 KB 가 장부 0 사이클로 돌아 G 가 멈췄다). */
static inline void rep_elem(jit_cpu_t *c, UINT32 ev)
{
    jit_pace_ev(c, ev, 1u);
    jit_pace_rep_end(c);
}
static inline UINT64 rep_paced(jit_cpu_t *c, UINT64 n, cpu_timing_ev_t ev)
{
    if (n) jit_pace_ev(c, (UINT32)ev, n);
    jit_pace_rep_end(c);                                 /* 바닥났으면 초인종 — `again` 이 경계로 나간다 */
    return n;
}
/* §movs-len (JIT_STATS=mem) — REP MOVS 한 번 (벌크 입구) 의 길이 분포.  [0] = 요청 (ECX × 폭) · [1] = 이번에 옮긴 바이트 (0 = 못 접음).
 *   칸 k = 바이트 ≤ 2^k (0 칸 = 0 바이트 · 마지막 칸 = 그 위 전부).  [2] = 폭별 (1·2·4·8 → 0..3) 요청 수. */
BOOLEAN g_movs_hist_on;
UINT64  g_movs_hist[2][16], g_movs_esz[4];
static inline unsigned movs_len_bin(UINT64 b) { if (!b) return 0; unsigned k = 1; while (k < 15u && (1ull << (k - 1u)) < b) k++; return k; }
static UINT64 bulk_copy_run_body(jit_cpu_t *c, UINT32 dst_strp, UINT32 src_strp,
                                 UINT32 src_seg, UINT32 wflags, UINT64 cx);
static UINT64 bulk_copy_run(jit_cpu_t *c, UINT32 dst_strp, UINT32 src_strp,
                            UINT32 src_seg, UINT32 wflags, UINT64 cx)
{
    if (__builtin_expect(!g_movs_hist_on, 1)) return bulk_copy_run_body(c, dst_strp, src_strp, src_seg, wflags, cx);
    const UINT32 esz = wflags & 7u;
    g_movs_hist[0][movs_len_bin(cx * esz)]++; g_movs_esz[esz == 1 ? 0 : esz == 2 ? 1 : esz == 4 ? 2 : 3]++;
    UINT64 n = bulk_copy_run_body(c, dst_strp, src_strp, src_seg, wflags, cx);
    g_movs_hist[1][movs_len_bin(n * esz)]++;
    return n;
}
static UINT64 bulk_copy_run_body(jit_cpu_t *c, UINT32 dst_strp, UINT32 src_strp,
                                 UINT32 src_seg, UINT32 wflags, UINT64 cx)
{
    cx = jit_pace_rep_cap(c, (UINT32)(CPU_EV_REP_MOVS), 0u, 0u, cx);   /* §pacer — 예산까지만 (나머지는 `again`) */
    UINT32  esz    = wflags & 7u;
    BOOLEAN devrun = (wflags >> 4) & 1u;                 /* dst MMIO 런 허용 */
    if ((wflags >> 5) & 1u) return 0;                    /* ★역방향 — 아직 원소 경로 (6단계) */
    UINT64  amask  = JLINK_STR_A32(dst_strp) ? 0xFFFFFFFFull : 0xFFFFull;
    UINT8   sd     = JLINK_STR_SLOT(dst_strp);           /* DI */
    UINT8   ss     = JLINK_STR_SLOT(src_strp);           /* SI */
    UINT8   segd   = JLINK_STR_SEG(dst_strp);            /* ES (의미상 못박힘) */
    UINT64  ixd    = c->gpr[sd] & amask;
    UINT64  ixs    = c->gpr[ss] & amask;
    UINT32  dlin   = (UINT32)(c->seg[segd].base + ixd);
    UINT32  slin   = (UINT32)(c->seg[src_seg].base + ixs);
    str_tok_t td, ts;
    /* 측정: dst(쓰기) → src(dst 에 맞춰 + 겹침).  옛 순방향 프리미티브 그대로. */
    if (!str_token(c, segd, dlin, esz, TRUE, cx, ixd, amask, devrun, &td)) return 0;
    if (td.mmio) td.count = jit_pace_rep_cap(c, (UINT32)CPU_EV_REP_MOVS, 0u, mmio_bus_cycles(td.gpa, TRUE, esz), td.count);   /* §pacer — 장치 런은 버스 시간까지 */
    if (!str_token_against(c, (UINT8)src_seg, slin, esz, FALSE, &td, ixs, amask, devrun, &ts)) return 0;
    if (ts.mmio) {                                       /* §dev-copy-run — 장치 원천: 원소 순서대로 */
        ts.count = jit_pace_rep_cap(c, (UINT32)CPU_EV_REP_MOVS, 0u,
                                    mmio_bus_cycles(ts.gpa, FALSE, esz) + (td.mmio ? mmio_bus_cycles(td.gpa, TRUE, esz) : 0u), ts.count);
        UINT64 n = str_dev_copy(&td, &ts, esz, ts.count);
        if (!n) return 0;
        str_tok_commit(&td, esz, n);
        return rep_paced(c, n, CPU_EV_REP_MOVS);
    }
    /* 실행 + 마감 (실제 쓴 수 = ts.count — 짧은 쪽). */
    if (!str_tok_copy(&td, &ts, esz, ts.count)) return 0; /* §탈출: 장치 사양 → 아무것도 안 씀 → 0 */
    str_tok_commit(&td, esz, ts.count);
    return rep_paced(c, ts.count, CPU_EV_REP_MOVS);
}
JIT_ABI UINT64 jit_helper_bulk_copy(jit_cpu_t *c, UINT32 dst_strp, UINT32 src_strp,
                            UINT32 src_seg, UINT32 wflags, UINT64 cx)
{
    UINT64 n = bulk_copy_run(c, dst_strp, src_strp, src_seg, wflags, cx);
    if (!n && cx) rep_elem(c, (UINT32)CPU_EV_REP_MOVS);   /* 원소 하나는 원소 경로로 간다 */
    return n;
}

/* ── §bulk — fill shape (stos) ──────────────────────────────────────────────
 * `n = bulk_run(f, elems((dst),cx), ±w)` 의 C 얼굴(fill).  자리 하나(dst=[ES:DI])를
 * 누산기(AL/AX/EAX = gpr[0])로 채운다.  옛 str_token+str_fill+commit 3 겹을 한 호출로.
 * ★순방향 전용(역방향은 0 반환→원소, 6단계).  값은 gpr[0] 에서 내부로 읽는다 (stos 의
 * 원천은 언제나 고정 AL/AX/EAX 라 인자가 필요 없다). */
static UINT64 bulk_fill_run(jit_cpu_t *c, UINT32 dst_strp, UINT32 wflags, UINT64 cx)
{
    cx = jit_pace_rep_cap(c, (UINT32)(CPU_EV_REP_STOS), 0u, 0u, cx);   /* §pacer — 예산까지만 (나머지는 `again`) */
    UINT32  esz    = wflags & 7u;
    BOOLEAN devrun = (wflags >> 4) & 1u;
    if ((wflags >> 5) & 1u) return 0;                    /* ★역방향 — 아직 원소 경로 (6단계) */
    UINT64  amask  = JLINK_STR_A32(dst_strp) ? 0xFFFFFFFFull : 0xFFFFull;
    UINT8   sd     = JLINK_STR_SLOT(dst_strp);           /* DI */
    UINT8   segd   = JLINK_STR_SEG(dst_strp);            /* ES */
    UINT64  ixd    = c->gpr[sd] & amask;
    UINT32  dlin   = (UINT32)(c->seg[segd].base + ixd);
    str_tok_t td;
    if (!str_token(c, segd, dlin, esz, TRUE, cx, ixd, amask, devrun, &td)) return 0;
    if (td.mmio) td.count = jit_pace_rep_cap(c, (UINT32)CPU_EV_REP_STOS, 0u, mmio_bus_cycles(td.gpa, TRUE, esz), td.count);   /* §pacer — 장치 런은 버스 시간까지 */
    /* 실행 + 마감 — 기존 wrapper 그대로 (값 = AL/AX/EAX, str_tok_fill 이 esz 로 자른다). */
    if (!jit_helper_str_fill(&td, wflags, td.count, c->gpr[0])) return 0; /* §탈출: 장치 사양 */
    jit_helper_str_commit(&td, wflags, td.count);
    return rep_paced(c, td.count, CPU_EV_REP_STOS);
}
JIT_ABI UINT64 jit_helper_bulk_fill(jit_cpu_t *c, UINT32 dst_strp, UINT32 wflags, UINT64 cx)
{
    UINT64 n = bulk_fill_run(c, dst_strp, wflags, cx);
    if (!n && cx) rep_elem(c, (UINT32)CPU_EV_REP_STOS);   /* 원소 하나는 원소 경로로 간다 */
    return n;
}

/* ── §bulk — last shape (lods) ──────────────────────────────────────────────
 * `n = bulk_run(f, elems((src),cx), ±w)` 의 C 얼굴(last).  src=[seg:SI] 런을 읽어
 * **마지막 원소를 누산기(AL/AX/EAX = gpr[0])** 에 둔다 (앞 원소 읽기는 토큰의 증명이
 * «폴트 없음» 을 보장하므로 관측상 마지막만 남는다).  읽기전용 — dc/vga 노트 없음.
 * ★순방향 전용(역방향 0 반환→원소).  누산기 폭 규칙: 8/16비트 보존, 32비트 zero-extend
 * (x86 partial-reg).  AL 쓰기는 파일(gpr[0])에 — tight-괄호면 reload-8 이 집으로 올린다. */
static UINT64 bulk_last_run(jit_cpu_t *c, UINT32 src_strp, UINT32 src_seg,
                            UINT32 wflags, UINT64 cx)
{
    cx = jit_pace_rep_cap(c, (UINT32)(CPU_EV_REP_LODS), 0u, 0u, cx);   /* §pacer — 예산까지만 (나머지는 `again`) */
    UINT32  esz  = wflags & 7u;
    if ((wflags >> 5) & 1u) return 0;                    /* ★역방향 — 원소 경로 (6단계) */
    UINT64  amask = JLINK_STR_A32(src_strp) ? 0xFFFFFFFFull : 0xFFFFull;
    UINT8   ss   = JLINK_STR_SLOT(src_strp);             /* SI */
    UINT64  ix   = c->gpr[ss] & amask;
    UINT32  slin = (UINT32)(c->seg[src_seg].base + ix);
    str_tok_t t;
    if (!str_token(c, (UINT8)src_seg, slin, esz, FALSE, cx, ix, amask, FALSE, &t)) return 0; /* RAM 만 (장치 읽기 런 없음) */
    if (t.mmio) return 0;                                /* 방어 — allow_mmio=FALSE 라 안 옴 */
    UINT64 last = str_tok_last(&t, esz, t.count);
    if (esz == 1)      c->gpr[0] = (c->gpr[0] & ~0xFFull)     | (last & 0xFFu);
    else if (esz == 2) c->gpr[0] = (c->gpr[0] & ~0xFFFFull)   | (last & 0xFFFFu);
    else               c->gpr[0] = (last & 0xFFFFFFFFull);   /* EAX — zero-extend */
    return rep_paced(c, t.count, CPU_EV_REP_LODS);
}
JIT_ABI UINT64 jit_helper_bulk_last(jit_cpu_t *c, UINT32 src_strp, UINT32 src_seg,
                            UINT32 wflags, UINT64 cx)
{
    UINT64 n = bulk_last_run(c, src_strp, src_seg, wflags, cx);
    if (!n && cx) rep_elem(c, (UINT32)CPU_EV_REP_LODS);   /* 원소 하나는 원소 경로로 간다 */
    return n;
}

/* ── §bulk — scan shape (REPE/REPNE CMPS·SCAS) ──────────────────────────────
 * str_token(s) + str_tok_scan 융합.  원소마다 비교(flags(a-b))하고 ZF 종료조건(cont:
 * 1=ZF 인 동안 계속=REPE · 0=!ZF 인 동안=REPNE)이 어긋난 원소까지의 수를 반환한다 —
 * 마지막 원소의 플래그가 c->rflags 에 남아 종료를 판정한다.  읽기전용(dc/vga 노트 없음).
 * ★순방향 전용(역방향 0 반환→원소).  cont 는 wflags 비트6. */
static UINT64 bulk_cmps_run(jit_cpu_t *c, UINT32 src_strp, UINT32 src_seg,
                            UINT32 dst_strp, UINT32 wflags, UINT64 cx)
{
    cx = jit_pace_rep_cap(c, (UINT32)(CPU_EV_REP_CMPS), 0u, 0u, cx);   /* §pacer — 예산까지만 (나머지는 `again`) */
    UINT32  esz  = wflags & 7u;
    BOOLEAN cont = (wflags >> 6) & 1u;
    if ((wflags >> 5) & 1u) return 0;                    /* ★역방향 — 원소 경로 (6단계) */
    UINT64  amask = JLINK_STR_A32(src_strp) ? 0xFFFFFFFFull : 0xFFFFull;
    UINT8   ssl  = JLINK_STR_SLOT(src_strp);             /* SI */
    UINT8   dsl_ = JLINK_STR_SLOT(dst_strp);             /* DI */
    UINT8   segd = JLINK_STR_SEG(dst_strp);              /* ES (오른쪽) */
    UINT64  ixs  = c->gpr[ssl] & amask;
    UINT64  ixd  = c->gpr[dsl_] & amask;
    UINT32  slin = (UINT32)(c->seg[src_seg].base + ixs);
    UINT32  dlin = (UINT32)(c->seg[segd].base + ixd);
    str_tok_t ts, td;
    if (!str_token(c, (UINT8)src_seg, slin, esz, FALSE, cx, ixs, amask, FALSE, &ts)) return 0;
    if (!str_token_against(c, segd, dlin, esz, FALSE, &ts, ixd, amask, FALSE, &td)) return 0;
    /* CMPS = flags(src - dst): 왼쪽=src-tok, 오른쪽=dst-tok. */
    return rep_paced(c, str_tok_scan(c, &ts, 0, &td, 0, esz, td.count, cont), CPU_EV_REP_CMPS);
}
JIT_ABI UINT64 jit_helper_bulk_cmps(jit_cpu_t *c, UINT32 src_strp, UINT32 src_seg,
                            UINT32 dst_strp, UINT32 wflags, UINT64 cx)
{
    UINT64 n = bulk_cmps_run(c, src_strp, src_seg, dst_strp, wflags, cx);
    if (!n && cx) rep_elem(c, (UINT32)CPU_EV_REP_CMPS);   /* 원소 하나는 원소 경로로 간다 */
    return n;
}

static UINT64 bulk_scas_run(jit_cpu_t *c, UINT32 mem_strp, UINT32 wflags, UINT64 cx)
{
    cx = jit_pace_rep_cap(c, (UINT32)(CPU_EV_REP_SCAS), 0u, 0u, cx);   /* §pacer — 예산까지만 (나머지는 `again`) */
    UINT32  esz  = wflags & 7u;
    BOOLEAN cont = (wflags >> 6) & 1u;
    if ((wflags >> 5) & 1u) return 0;                    /* ★역방향 — 원소 경로 (6단계) */
    UINT64  amask = JLINK_STR_A32(mem_strp) ? 0xFFFFFFFFull : 0xFFFFull;
    UINT8   ml   = JLINK_STR_SLOT(mem_strp);             /* DI */
    UINT8   segm = JLINK_STR_SEG(mem_strp);              /* ES */
    UINT64  ix   = c->gpr[ml] & amask;
    UINT32  lin  = (UINT32)(c->seg[segm].base + ix);
    UINT64  acc  = c->gpr[0];                            /* AL/AX/EAX — do_sub 이 esz 로 자른다 */
    str_tok_t t;
    if (!str_token(c, segm, lin, esz, FALSE, cx, ix, amask, FALSE, &t)) return 0;
    /* SCAS = flags(acc - mem): 왼쪽=acc(값), 오른쪽=mem-tok. */
    return rep_paced(c, str_tok_scan(c, (const str_tok_t *)0, acc, &t, acc, esz, t.count, cont), CPU_EV_REP_SCAS);
}
JIT_ABI UINT64 jit_helper_bulk_scas(jit_cpu_t *c, UINT32 mem_strp, UINT32 wflags, UINT64 cx)
{
    UINT64 n = bulk_scas_run(c, mem_strp, wflags, cx);
    if (!n && cx) rep_elem(c, (UINT32)CPU_EV_REP_SCAS);   /* 원소 하나는 원소 경로로 간다 */
    return n;
}

/* ── §bulk — port shape (ins/outs) ──────────────────────────────────────────
 * str_token(mem) + str_tok_port 융합.  포트(DX)는 헬퍼가 gpr[2] 에서 내부로.  is_in
 * (wflags 비트3): INS = 포트→[ES:DI](자리를 쓴다) · OUTS = [seg:SI]→포트(자리를 읽는다).
 * 메모리 쪽은 RAM 만(장치 목적지·#GP(IOPL) → 0 반환→원소).  순방향 전용.  «통째로» 의
 * 근거가 memcpy 와 다르다: 포트는 하드웨어도 순서대로 N 번 치므로 순서 보존이 근거. */
static UINT64 bulk_port_run(jit_cpu_t *c, UINT32 mem_strp, UINT32 mem_seg,
                            UINT32 wflags, UINT64 cx)
{
    cx = jit_pace_rep_cap(c, (UINT32)(((wflags >> 3) & 1u) ? CPU_EV_REP_INS : CPU_EV_REP_OUTS), ioport_bus_ns((UINT16)c->gpr[2]), 0u, cx);   /* §pacer — 예산까지만 (나머지는 `again`) */
    UINT32  esz   = wflags & 7u;
    BOOLEAN is_in = (wflags >> 3) & 1u;                  /* INS = 자리 쓰기 */
    if ((wflags >> 5) & 1u) return 0;                    /* ★역방향 — 원소 경로 (6단계) */
    UINT64  amask = JLINK_STR_A32(mem_strp) ? 0xFFFFFFFFull : 0xFFFFull;
    UINT8   ml    = JLINK_STR_SLOT(mem_strp);            /* DI(ins) / SI(outs) */
    UINT64  ix    = c->gpr[ml] & amask;
    UINT32  lin   = (UINT32)(c->seg[mem_seg].base + ix);
    str_tok_t t;
    if (!str_token(c, (UINT8)mem_seg, lin, esz, (BOOLEAN)is_in, cx, ix, amask, FALSE, &t)) return 0; /* 메모리 RAM 만 */
    {   /* STRIO_VERIFY=1 (debug) — the token's GPA against a fresh walk of the guest page tables */
        static int on = -1; static UINT32 nchk, nbad;
        if (on < 0) { const char *e = getenv("STRIO_VERIFY"); on = (e && *e && *e != '0'); }
        if (on) {
            extern vcpu_t *vcpu;
            UINT32 p = 0; BOOLEAN ok = guest_lin_to_phys(vcpu, lin, &p);
            if (!ok || p != t.gpa) {
                if (nbad++ < 64)
                    serial_printf("[strio-verify] ★MISMATCH %s port=%x lin=%x token-gpa=%x walk=%x%s n=%lu\n",
                                  is_in ? "INS" : "OUTS", (UINT64)(c->gpr[2] & 0xFFFFu), (UINT64)lin,
                                  (UINT64)t.gpa, (UINT64)p, ok ? "" : "(not present)", (UINT64)t.count);
            }
            if ((nchk++ & 4095u) == 0)
                serial_printf("[strio-verify] %u runs checked, %u mismatched\n", (UINT64)nchk, (UINT64)nbad);
        }
    }
    if (!str_tok_port(c, &t, esz, t.count, is_in)) return 0;   /* §탈출: #GP(IOPL)·장치 → 아무것도 안 침 */
    if (is_in) str_tok_commit(&t, esz, t.count);          /* INS 는 메모리에 썼다 — 낡은 번역 무효화 (bulk_copy 와 같다) */
    return rep_paced(c, t.count, is_in ? CPU_EV_REP_INS : CPU_EV_REP_OUTS);
}
JIT_ABI UINT64 jit_helper_bulk_port(jit_cpu_t *c, UINT32 mem_strp, UINT32 mem_seg,
                            UINT32 wflags, UINT64 cx)
{
    UINT64 n = bulk_port_run(c, mem_strp, mem_seg, wflags, cx);
    if (!n && cx) rep_elem(c, (UINT32)(((wflags >> 3) & 1u) ? CPU_EV_REP_INS : CPU_EV_REP_OUTS));   /* 원소 하나는 원소 경로로 간다 */
    return n;
}

/* ★«scan» 의 겹 (SysV 여섯) — `wflags` 비트 5 = ZF 로 계속(REPE) · 토큰이 NULL 인 쪽은 `val`.
 *   → 실제로 돈 원소 수 (번역 코드가 `t.count` 에 되쓴다).  플래그는 c->rflags 에 직접 (calc 가 읽는다). */
JIT_ABI UINT64 jit_helper_str_scan(jit_cpu_t *c, const void *ltok, const void *rtok,
                           UINT32 wflags, UINT64 val, UINT64 n)
{
    return str_tok_scan(c, (const str_tok_t *)ltok, val, (const str_tok_t *)rtok, val,
                        wflags & 7u, n, (wflags & 32u) != 0);
}

/* ★«last» 의 겹 — REP LODS: 마지막 원소 값. */
JIT_ABI UINT64 jit_helper_str_last(const void *tok, UINT32 wflags, UINT64 n)
{
    return str_tok_last((const str_tok_t *)tok, wflags & 7u, n);
}

/* ★«포트 런» (REP INS/OUTS) — 방향은 `wflags` 의 쓰기 비트다: INS 가 자리를 쓴다
 *   (`STRIO_PRIMS` 에서 유도된 그 사실이고 토큰이 이미 그 비트를 든다).
 *   0 = 못 접었다(#GP(IOPL) · 장치 목적지) → 정본이 이어받는다, 아무것도 안 쳤다.
 * ★반환을 UINT32 로 둔다 — 번역 코드가 `test eax, eax` 로 본다. */
JIT_ABI UINT32 jit_helper_strio_run(jit_cpu_t *c, void *tok, UINT32 wflags, UINT64 n)
{
    return str_tok_port(c, (str_tok_t *)tok, wflags & 7u, n,
                        (BOOLEAN)((wflags & 8u) != 0u)) ? 1u : 0u;
}

/* 장치 포트와 «움직이는 자리» 사이의 전송 (열다섯째 셰이프).  ★새 어휘가 0 이다 —
 * `string` 의 `STR`·`advance` 와 `inout` 의 `PORT` 를 곱한 것뿐이고, 전송 자체는
 * 위의 `jit_helper_strio` 가 «유일한 사본» 으로 진다. */
/* 정의는 바로 아래(같은 파일)다. */
void jit_helper_strio(vcpu_t *v, jit_cpu_t *c, UINT16 port, UINT32 esz,
                      BOOLEAN is_in, BOOLEAN a32, UINT8 seg,
                      str_ref_t *r, UINT32 lin, UINT64 rax_save);
/* ★★INS/OUTS 의 «한 원소» — **레지스터 상태에서** 통째로 (2026-09-09).
 *
 * `jit_helper_strio` 는 «해결된 끝점»(`str_ref_t*` + `lin`)을 받는다.  그 이음매는
 * `do_insouts` 의 루프에는 맞지만(원소마다 `ptr` 을 레지스터에 안 쓰고 지역으로
 * 굴린다) **번역 코드에는 못 맞춘다** — 번역 코드가 `str_ref_t` 를 스택에 세워 포인터를 넘길
 * 수는 없다.
 * ∴ 이음매를 깔때기 쪽으로 민다: 끝점 해결까지 이 안에서 한다.  인수는 이미 있는
 *   한 바이트(`strp` = 슬롯 | 주소크기 | 세그먼트)와 폭·방향뿐이고, 그 셋이 전부
 *   **축이 굽힌 상수**다 (OUTS 의 세그먼트만 디코더가 정한 값이라 풀에서 온다).
 * ★포트는 **암묵 자리**(DX)라 인수가 아니다 — 인코딩의 사실이다.
 * ★#AC 를 «안» 낸다: `do_insouts` 는 그것을 안 낸다 (정본의 비대칭 — `do_string`
 *   쪽과 다르다).  그 사실을 여기서도 그대로 지킨다.
 * ★실패(끝점을 못 풀었다) = FALSE → 부르는 쪽이 폴백한다 (VM 이 다시 한다). */
/* ★★INS/OUTS 의 «한 원소» — 방향마다 하나씩.  **인수를 한 워드로 접는다**
 * (`inout.dsl` 이 「flags = 폭 | IN | IMM」로 쓰는 그 관용구):
 *     flags = 폭(esz) | (주소 크기가 32 면 0x8)
 * ★비트 3 인 이유: 겹 호출 서술자의 폭 칸이 **UINT8** 이라 그 위는 안 든다.
 * ★그 둘이 축이라 **특수화마다 굳은 상수**이고, 겹 호출 서술자의 `warg` 가 그대로
 *   나른다 — 새 인수 기구가 필요 없다.
 * ★INS 는 목적이 **ES 고정**이라 세그먼트 인수가 «없다».  OUTS 만 원천 세그먼트를
 *   받는다 (접두사가 덮는 값 — 디코더가 정리해 풀에 담아 둔 그것).
 * ★포트(DX)·끝점 해결·`ioport_dispatch`·누산기 규율은 전부 이 안에서 한다. */
static BOOLEAN strio_elem(jit_cpu_t *c, UINT32 flags, UINT8 seg, BOOLEAN is_in)
{
    /* ★폭은 **비트 0-2** 다 — 비트 3 이 주소 크기다.  `& 0xFF` 로 읽으면 a32 폼의
     *   폭이 10 이 되어 probe·포트 폭이 다 틀린다.  실측: SeaBIOS 의
     *   `67 F3 6D`(a32 rep insw) 가 «런» 의 원소 팔로 들어오자 FreeDOS 가
     *   「sector not found」로 멈췄다 — 옛 판은 REP 를 정본 루프가 들어 이 겹이
     *   a32 로 불린 적이 없었다. */
    UINT32  esz  = flags & 0x7u;
    BOOLEAN a32  = (BOOLEAN)((flags & 0x8u) != 0u);
    UINT8   slot = is_in ? 7u : 6u;                        /* DI / SI */
    UINT64  amask = a32 ? 0xFFFFFFFFull : 0xFFFFull;
    UINT64  ix   = c->gpr[slot] & amask;
    UINT32  lin  = (UINT32)(c->seg[seg].base + ix);
    UINT16  port = (UINT16)(c->gpr[2] & 0xFFFFu);          /* DX — 암묵 자리 */
    UINT64  rax_save = c->hv->ops->get_rax(c->hv);
    str_ref_t r;
    /* ★#GP(IOPL) — 전송 «전», rip 을 올리기 «전» (IN/OUT 의 `jit_helper_io_gp` 와
     *   같은 규칙).  무장만 하고 물러선다 — 번역 코드는 bail 하고 경계가 전달한다
     *   (`jit_deliver_pending`).  «런» 의 원소 팔이 이 겹을 지나므로 여기가 그 검사의 자리다. */
    if (io_port_gp(c, port, esz)) { pm_fault(13, 0); return FALSE; }
    if (!str_probe(c, lin, esz, is_in, &r)) return FALSE;  /* 폴백 — VM 이 다시 */
    jit_helper_strio(c->hv, c, port, esz, is_in, a32, seg, &r, lin, rax_save);
    return TRUE;
}
JIT_ABI BOOLEAN jit_helper_strio_in_elem(jit_cpu_t *c, UINT32 flags)
{ return strio_elem(c, flags, VM_SEG_ES, TRUE); }
JIT_ABI BOOLEAN jit_helper_strio_out_elem(jit_cpu_t *c, UINT32 flags, UINT32 seg)
{ return strio_elem(c, flags, (UINT8)(seg & 7u), FALSE); }


/* INS/OUTS — string device I/O.  Routes to the EXACT backend the VM's IOIO
 * exit uses: ioport_dispatch's str_fn does the whole architectural job
 * (memory transfer, DF-directed SI/DI advance, REP CX=0 — or the unclaimed-
 * port drop) through the GET_x/SET_x/vcpu_seg ops vtable, which during
 * interpretation reaches the live jit_cpu_t (§2.7).  Identical behavior
 * to the hypervisor path by construction — device-routed, diff-exempt.
 * The ioport_io_t fields mirror what the SVM/VMX exit decoder reports
 * (svm_get_io_info): element size, REP, address size, and the SI operand's
 * effective segment (override-resolved; INS ignores it — ES is fixed). */
/* ★★INS/OUTS 의 «한 원소» — 장치와 «움직이는 자리» 사이의 전송.
 *
 * 이 함수가 그 전송의 **유일한 사본**이다: 아래 `do_insouts` 의 루프와 원소 겹
 * (`strio_elem` · §dsl-strio)이 **둘 다** 이것을 부른다 —
 * `jit_helper_inout` 이 IN/OUT 에 대해 서 있는 그 자리다 (규칙은 `ioport_dispatch` 가 진다).  ∴ 이관이
 * 장치 계층의 규칙을 **다시 적지 않는다**.
 *
 * ★자리의 «해결»(str_probe)은 부르는 쪽이 한다.
 * ★RAX 는 **피연산자가 아니라 스크래치**다 — 장치가 값을 놓고 가는 통로이고,
 *   INS/OUTS 는 누산기를 바꾸지 않는다.  그래서 여기서 저장값을 되돌린다
 *   (원소마다 되돌려도 루프의 마지막 값과 같다 — 원소 사이에 아무도 안 끼어든다). */
/* ★★«한 원소» 의 **포트 쪽** — RAX 를 통로로 `ioport_dispatch` 를 부르는 그 모양.
 *   원소 경로(아래 `jit_helper_strio`)와 «포트 런»(`str_tok_port`)이 이 함수를 같이
 *   쓴다 — 메모리 쪽(자리 ↔ 호스트 포인터)만 다르다.  IN 은 장치가 놓고 간 값을
 *   돌려주고, OUT 은 `val` 을 RAX 에 실어 친다.  RAX 복원은 부르는 쪽이 끝에서 한다.
 * ★`addr_size`·`seg` 는 `is_str` 일 때만 뜻이 있다(ioport.h) — 여기는 비문자열
 *   단일 접근이라 0 으로 둔다. */
static UINT64 strio_port(jit_cpu_t *c, UINT16 port, UINT32 esz, BOOLEAN is_in,
                         UINT64 rax_save, UINT64 val)
{
    ioport_io_t single = { .port = port, .is_in = is_in, .size = (UINT8)esz,
                           .is_rep = TRUE, .is_str = FALSE,          /* is_rep = 문자열 원소 (읽는 곳은 §hyb-meter 뿐) */
                           .addr_size = 0, .seg = 0 };
    UINT64 emask = (esz == 1) ? 0xFFull : (esz == 2) ? 0xFFFFull : 0xFFFFFFFFull;
    if (is_in) {
        ioport_dispatch(&single);                       /* device read -> RAX */
        return c->hv->ops->get_rax(c->hv) & emask;
    }
    c->hv->ops->set_rax(c->hv, (rax_save & ~emask) | (val & emask));
    ioport_dispatch(&single);                           /* device write <- RAX */
    return 0;
}

void jit_helper_strio(vcpu_t *v, jit_cpu_t *c, UINT16 port, UINT32 esz,
                      BOOLEAN is_in, BOOLEAN a32, UINT8 seg,
                      str_ref_t *r, UINT32 lin, UINT64 rax_save)
{
    (void)v; (void)a32; (void)seg;
    if (is_in) str_store_ref(c, r, lin, esz, strio_port(c, port, esz, TRUE, rax_save, 0));
    else       (void)strio_port(c, port, esz, FALSE, rax_save, str_load_ref(c, r, lin, esz));
    c->hv->ops->set_rax(c->hv, rax_save);
}


/* INT imm8 — real mode = IVT push (jit_deliver_irq); PE = IDT gate via
 * jit_deliver_intr_pm/v86 (is_software gate-DPL check).  Delivery sets RIP, so
 * no advance.  Mirrors the INT case. */
/* Shared INT-family vectoring: INT n / INT3 / INTO all push the return frame and
 * vector through the IDT gate (PM/V86) or IVT (real).  `iopl_sensitive` = the V86
 * IOPL<3 #GP gate, which applies to INT n (Bochs soft_int.cc INT_Ib) but NOT to
 * INT3/INTO ("INT 3 is not IOPL sensitive" — soft_int.cc:97).  All three set
 * soft_int=1 in Bochs (INT n = BX_SOFTWARE_INTERRUPT, INT3/INTO = BX_SOFTWARE_
 * EXCEPTION), so the gate-DPL<CPL check applies to all → is_software=TRUE. */
static step_res_t ih_int_vec(jit_cpu_t *c, UINT8 ilen,
                             UINT8 vec, BOOLEAN iopl_sensitive)
{
    g_undef_flags |= RFLAGS_IF | RFLAGS_TF;   /* IF unverifiable via TF: post-delivery #DB gate clears it */
    if (c->cr0 & 0x1u) {                             /* PE=1: PM or V86 */
        /* V86 IOPL<3 (no VME): INT n #GPs(0) BEFORE the IDT walk — the monitor
         * reflects it (Bochs v86_redirect_interrupt tail).  Fault: the pushed
         * return EIP is the INT n itself (RIP unadvanced), unlike the vectored
         * case below where it is the next instruction. */
        if (iopl_sensitive && v86_iopl_gp(c)) { pm_fault(13, 0); return pm_deliver_fault(c->hv, c); }
        c->rip = (UINT32)(c->rip + ilen);            /* return EIP = next insn */

        /* VME software INT n (INT n only — iopl_sensitive): consult the TSS
         * redirection bitmap BEFORE the IDT delivery (Bochs exception.cc
         * interrupt() v8086 gate -> v86_redirect_interrupt).  RIP is already the
         * return IP the redirect frame pushes. */
        if (iopl_sensitive && (c->rflags & RFLAGS_VM) && (c->cr4 & 0x1u)) {
            switch (jit_v86_redirect_intr(c->hv, c, vec)) {
                case V86RED_DONE:       return STEP_OK;
                case V86RED_GP:         c->rip -= ilen; pm_fault(13, 0);
                                        return pm_deliver_fault(c->hv, c);   /* fault: RIP restart */
                case V86RED_FALLBACK:   c->rip -= ilen; return STEP_FALLBACK;
                case V86RED_TO_MONITOR: break;   /* IOPL==3: ordinary IDT delivery below */
            }
        }

        BOOLEAN ok = (c->rflags & RFLAGS_VM)
                   ? jit_deliver_intr_v86(c->hv, c, vec, TRUE, -1)
                   : jit_deliver_intr_pm (c->hv, c, vec, TRUE, -1);
        if (!ok) {
            c->rip -= ilen;   /* restore: RIP = the INT instruction (fault-restart EIP) */
            /* An architectural gate fault (empty/invalid gate or soft-INT DPL<CPL →
             * #GP; valid-type P=0 → #NP; err=vec*8+2) recorded by the pre-checks is
             * delivered in-jit to the V86 monitor's fault handler — EMM386 reflects
             * INT n through its empty IVT-shadow gates via #GP, the DOS-idle INT
             * 16h/1Ch/28h hot path.  (Unmodeled edges left g_v86_gate_fault_vec 0 → VM.) */
            if ((c->rflags & RFLAGS_VM) && g_v86_gate_fault_vec) {
                pm_fault(g_v86_gate_fault_vec, g_v86_gate_fault_err);
                return pm_deliver_fault(c->hv, c);
            }
            /* PM (non-V86) twin: a CPL3 software INT n through a present gate whose
             * DPL < CPL raises #GP(vec*8+2), which the DPMI host / KRNL386 reflects.
             * Deliver it in-jit — the #GP gate is ring-0 (inter-priv path), and
             * pm_deliver_fault vectors with is_software=FALSE so the gate-DPL check
             * is not re-applied.  (Other bail reasons left the record 0 → VM.) */
            if (!(c->rflags & RFLAGS_VM) && g_pm_gate_fault_vec) {
                pm_fault(g_pm_gate_fault_vec, g_pm_gate_fault_err);
                return pm_deliver_fault(c->hv, c);
            }
            return STEP_FALLBACK; }   /* unmodeled → VM (clean) */
        return STEP_OK;
    }
    c->rip = (c->rip + ilen) & 0xFFFFull;
    jit_deliver_irq_sw(c, vec);                      /* §pacer — 소프트웨어 INT 의 비용 */
    return STEP_OK;
}

static step_res_t ih_int(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT64 imm)
{
    (void)mode;
    if (g_fb_mask & FB_INTN) return STEP_FALLBACK;
    return ih_int_vec(c, ilen, (UINT8)imm, /*iopl_sensitive=*/TRUE);
}

/* INT3 (0xCC, vec 3) — software breakpoint.  NOT IOPL-sensitive in V86 (Bochs
 * soft_int.cc:97); JemmEx plants these to single-step V86 code, so they vector to
 * the ring-0 monitor exactly like INT n.  Return EIP = next insn (trap). */
static step_res_t ih_int3(jit_cpu_t *c, UINT8 ilen, UINT8 mode)
{
    (void)mode;
    if (g_fb_mask & FB_INTN) return STEP_FALLBACK;
    return ih_int_vec(c, ilen, 3, /*iopl_sensitive=*/FALSE);
}

/* INTO (0xCE, vec 4) — overflow trap.  No-op when OF=0; otherwise vectors like
 * INT3 (not IOPL-sensitive, Bochs soft_int.cc INTO).  Return EIP = next insn. */
static step_res_t ih_into(jit_cpu_t *c, UINT8 ilen, UINT8 mode)
{
    if (g_fb_mask & FB_INTN) return STEP_FALLBACK;
    if (!(c->rflags & RFLAGS_OF)) { advance_rip_s(c, ilen, mode); return STEP_OK; }
    return ih_int_vec(c, ilen, 4, /*iopl_sensitive=*/FALSE);
}


#if DEBUG_MODE >= 1 && DEBUG_FREEZE
/* Layer 4: catch a V86/real IRET whose popped return lands in the IVT/BDA
 * (lin < 0x500) — code never lives there, so the IRET frame was corrupt (the
 * PoP/JEMMEX derail to 0:13).  Reports the corrupting transfer (from->to) AT the
 * IRET and freezes — one step earlier than L1's garbage-exec fetch guard, and
 * with the source.  One-shot.  (A wrong-but-VALID-looking return — e.g. mid-
 * instruction — would need a delivery/return frame shadow, which a V86 MONITOR's
 * legitimate frame synthesis makes false-positive-prone; that residual case
 * stays on L1.) */
static void dbg_iret_target_guard(const char *kind, UINT32 fcs, UINT32 fip,
                                  UINT32 tcs, UINT32 tip)
{
    /* NOTE: an earlier NT-bit heuristic was REMOVED — boot logs proved NT=1 is
     * NORMAL in JEMMEX V86/real IRET frames (it carries NT in the guest's flag
     * image), so it can't distinguish a corrupt frame.  No flag/reserved bit
     * separated the observed "corrupt" frame (0x7a02) from benign ones (0x7246).
     * A return into the IVT/BDA (lin < 0x500) IS definitively a derail (code never
     * lives there) — zero false-positive risk, so this one freezes + full-dumps. */
    UINT32 to_lin = (((UINT32)(UINT16)tcs) << 4) + (tip & 0xFFFFu);
    if (to_lin >= 0x500u) return;
    static BOOLEAN fired;
    if (fired) return;
    fired = TRUE;
    void debug_freeze_request(const char *, BOOLEAN);
    serial_printf("[iret-derail] %a return to %x:%x (lin=%x) from %x:%x — into IVT/BDA "
                  "(corrupt IRET frame); freezing\n",
                  kind, (UINT64)(UINT16)tcs, (UINT64)(tip & 0xFFFFu), (UINT64)to_lin,
                  (UINT64)fcs, (UINT64)fip);
    debug_freeze_request("V86/real IRET into garbage (IVT/BDA)", TRUE);
}
#endif
/* IRET/IRETD — PM 32-bit same-privilege return + return-to-V86 handled here; all
 * else (16-bit PM, NT task return, ring change, unmodelable CS) → VM.  real/V86
 * (IOPL=3) = IVT-style flag+CS:IP pop.  Mirrors the IRET case. */
static step_res_t do_iret_(jit_cpu_t *c, UINT8 ilen, UINT8 mode, BOOLEAN is_iretd);
static step_res_t do_iret(jit_cpu_t *c, UINT8 ilen, UINT8 mode, BOOLEAN is_iretd)
{
    BOOLEAN pe = (BOOLEAN)(c->cr0 & 1u), v86 = (BOOLEAN)((c->rflags & RFLAGS_VM) != 0);
    UINT8 cpl0 = c->cpl;
    step_res_t r = do_iret_(c, ilen, mode, is_iretd);
    if (r == STEP_OK)
        jit_pace_ev(c, !pe ? CPU_EV_IRET_RM : v86 ? CPU_EV_IRET_V86
                      : (c->cpl > cpl0 || (c->rflags & RFLAGS_VM)) ? CPU_EV_IRET_PM_OUTER : CPU_EV_IRET_PM, 1);
    return r;
}
/* §frame-once — 짚은 프레임의 i 번째 원소 (폭 w). */
static inline UINT64 frame_rd(UINT32 p, UINT32 w, UINT32 i)
{ return w == 4u ? mem_read32(p + 4u*i) : mem_read16(p + 2u*i); }
static step_res_t do_iret_(jit_cpu_t *c, UINT8 ilen, UINT8 mode, BOOLEAN is_iretd)
{
    (void)ilen;
    if (g_fb_mask & FB_IRET) return STEP_FALLBACK;
    UINT32 dbg_fcs = (UINT32)c->seg[VM_SEG_CS].selector, dbg_fip = (UINT32)c->rip;
    (void)dbg_fcs; (void)dbg_fip;   /* irqdbg from-state (real-mode tail unrecorded) */
    BOOLEAN is32 = (mode & 1u) != 0;
    if (c->cr0 & 0x1u) {                             /* PE=1 */
        if (!(c->rflags & RFLAGS_VM)) {              /* true PM */
            if (c->rflags & (1ull << 14)) {          /* NT: 백링크 태스크 복귀 (§tss-switch, Bochs iret.cc) */
                UINT32 link;
                if (!sys_rd(c, (UINT32)c->tr.base, 2, &link)) return STEP_FALLBACK;
                UINT16 lsel = (UINT16)link;
                if (lsel & 0x4u) { pm_fault(10, (UINT16)(lsel & 0xFFFCu)); return pm_deliver_fault(c->hv, c); }
                UINT8 ld[8]; UINT32 dl; BOOLEAN lb;
                if (!tss_fetch_desc(c, lsel, ld, &dl, &lb)) {
                    if (!lb) return STEP_FALLBACK;
                    pm_fault(10, (UINT16)(lsel & 0xFFFCu)); return pm_deliver_fault(c->hv, c);
                }
                UINT8 t = ld[5] & 0x1Fu;
                if (t != 0x03u && t != 0x0Bu) { pm_fault(10, (UINT16)(lsel & 0xFFFCu)); return pm_deliver_fault(c->hv, c); }  /* busy TSS 여야 */
                if ((ld[5] & 0x80u) == 0)     { pm_fault(11, (UINT16)(lsel & 0xFFFCu)); return pm_deliver_fault(c->hv, c); }
                return tss_switch(c, lsel, ld, TSW_IRET, (UINT32)(c->rip + ilen), FALSE, 0);
            }
            UINT8   w      = is_iretd ? 4u : 2u;                       /* frame element size */
            BOOLEAN ssz32  = vm_seg_is_32bit(c->seg[VM_SEG_SS]);
            UINT64  spmask = ssz32 ? 0xFFFFFFFFull : 0xFFFFull;
            UINT64  sp = (ssz32 ? c->gpr[4] : (c->gpr[4] & 0xFFFFull)) & spmask;
            UINT64 newip, newcs, newfl;
            UINT32 fp;
            if (stack_frame_phys(c, sp, 3u*w, w, spmask, &fp)) {     /* §frame-once */
                newip = frame_rd(fp, w, 0); newcs = frame_rd(fp, w, 1); newfl = frame_rd(fp, w, 2);
            } else {
                if (!stack_probe(c, sp, w) || !stack_probe(c, (sp+w)&spmask, w) ||
                    !stack_probe(c, (sp+2u*w)&spmask, w))            return STEP_FALLBACK;
                stack_read(c, sp,                w, &newip);
                stack_read(c, (sp+w)    & spmask, w, &newcs);
                stack_read(c, (sp+2u*w) & spmask, w, &newfl);
            }
            UINT8 cpl = c->cpl;                  /* tracked CPL, not CS.RPL (fake-CPL sweep) */
            UINT8 rpl = (UINT16)newcs & 3u;

            if (is_iretd && (newfl & RFLAGS_VM)) {   /* IRETD return to V86 (32-bit frame) */
                if (cpl != 0) return STEP_FALLBACK;
                UINT32 fr[6], fv;
                if (stack_frame_phys(c, sp + 12u, 24u, 4u, 0xFFFFFFFFull, &fv)) {   /* §frame-once */
                    for (UINT32 k = 0; k < 6; k++) fr[k] = mem_read32(fv + 4u*k);
                } else {
                    for (UINT32 k = 3; k <= 8; k++)
                        if (!stack_probe(c, sp + 4u*k, 4)) return STEP_FALLBACK;
                    UINT64 t;
                    for (UINT32 k = 0; k < 6; k++) { stack_read(c, sp + 12u + 4u*k, 4, &t); fr[k] = (UINT32)t; }
                }
                g_undef_flags |= RFLAGS_IF | RFLAGS_TF;   /* IF clobbered by the post-IRET TF #DB */
                c->rflags = (newfl & 0x003FFFFFull) | 0x2ull;
                c->cpl = 3;                              /* V86 mode runs at CPL 3 (privileged
                                                          * insns/#AC/paging U-S key on tracked CPL) */
                load_seg_realmode(c, VM_SEG_CS, (UINT16)newcs);
                load_seg_realmode(c, VM_SEG_SS, (UINT16)fr[1]);
                load_seg_realmode(c, VM_SEG_ES, (UINT16)fr[2]);
                load_seg_realmode(c, VM_SEG_DS, (UINT16)fr[3]);
                load_seg_realmode(c, VM_SEG_FS, (UINT16)fr[4]);
                load_seg_realmode(c, VM_SEG_GS, (UINT16)fr[5]);
                c->gpr[4] = fr[0];
                c->rip = (UINT32)newip & 0xFFFFu;
                irqdbg_rec(6, 0, (UINT16)(c->rflags & 0xFFFFu), dbg_fcs, dbg_fip, (UINT32)(UINT16)newcs, (UINT32)c->rip);
                irqev_dlv(IRQEV_IRET_V86, 0, (UINT16)(c->rflags & 0xFFFFu),
                          (UINT16)dbg_fcs, dbg_fip, (UINT16)newcs, (UINT32)c->rip);
#if DEBUG_MODE >= 1 && DEBUG_FREEZE
                dbg_iret_target_guard("IRETD-v86", dbg_fcs, dbg_fip, (UINT32)(UINT16)newcs, (UINT32)c->rip);
#endif
                /* §vme-vif — VIF ∧ VIP in V86 under CR4.VME is the «inconsistent VME state»: the first fetch at the
                 * target #GPs(0) (Bochs cpu.cc prefetch · the silicon does the same — tcpuvif HV golden).  A V86
                 * monitor (XP NTVDM) returns with both set to have a pending virtual interrupt delivered at once. */
                if ((c->cr4 & 0x1u) && (c->rflags & (1ull << 19)) && (c->rflags & (1ull << 20))) {
                    pm_fault(13, 0);
                    return pm_deliver_fault(c->hv, c);
                }
                return STEP_OK;
            }

            /* return CS: non-null, RPL >= CPL, walkable; non-conforming DPL==RPL
             * (conforming DPL<=RPL).  Null CS and RPL<CPL are delivered in-jit
             * (Bochs iret_protected: #GP(0) / #GP(selector) — DOS4GW's IRET
             * virtualization plants a null return CS on purpose, so this fault
             * fires once per app-IRET unwind); walk/type mismatches → VM. */
            if (((UINT16)newcs & 0xFFFCu) == 0) {                        /* null CS → #GP(0) */
                pm_fault(13, 0);
                return pm_deliver_fault(c->hv, c);
            }
            if (rpl < cpl) {                                             /* RPL<CPL → #GP(sel) */
                pm_fault(13, (UINT16)(newcs & 0xFFFCu));
                return pm_deliver_fault(c->hv, c);
            }
            /* check_cs with the same args as Bochs iret_protected (check_rpl=0,
             * check_cpl=RPL) — classifies #GP(sel)/#NP(sel) for non-code/DPL-
             * mismatch/not-present return CS so they deliver in-jit (DOS4GW's
             * IRET virtualization plants an unwalkable CS on purpose, once per
             * app-IRET unwind); only the unclassified edges (paged descriptor
             * fetch …) still fall back. */
            vm_seg_t ncs; UINT8 tdpl;
            pmseg_res_t rcs = pm_check_cs(c, (UINT16)newcs, /*check_rpl=*/0,
                                          /*check_cpl=*/rpl, &ncs, &tdpl);
            if (rcs == PMSEG_FAULT)  return pm_deliver_fault(c->hv, c);
            if (rcs != PMSEG_OK)     return STEP_FALLBACK;

            /* EFLAGS change mask — IF only if CPL<=IOPL, IOPL/VIF/VIP only if CPL==0,
             * AC/ID/VIF/VIP are 32-bit-frame only.  NT cleared via the mask. */
            UINT64 mask = RFLAGS_CF | RFLAGS_PF | RFLAGS_AF | RFLAGS_ZF | RFLAGS_SF
                        | RFLAGS_TF | RFLAGS_DF | RFLAGS_OF | (1ull << 14);
            if (w == 4) { mask |= (1ull << 18) | c->efl_id;             /* AC, ID (§cpu-part — 486: no ID) */
                          if (cpl == 0) mask |= (1ull << 19) | (1ull << 20); }  /* VIF, VIP */
            if (if_writable(c)) mask |= RFLAGS_IF;
            if (cpl == 0)       mask |= 0x3000ull;                       /* IOPL */
            g_undef_flags |= RFLAGS_IF | RFLAGS_TF;   /* IF clobbered by the post-IRET TF #DB */
            UINT64 ipmask = (w == 4) ? 0xFFFFFFFFull : 0xFFFFull;

            if (rpl == cpl) {                        /* RETURN TO SAME LEVEL */
                if ((newip & ipmask) > ncs.limit) {  /* branch_far: EIP > limit → #GP(0),
                                                      * before any commit (Bochs order) */
                    pm_fault(13, 0);
                    return pm_deliver_fault(c->hv, c);
                }
                c->rflags = ((c->rflags & ~mask) | (newfl & mask)) | 0x2ull;
                c->gpr[4] = ssz32 ? ((sp + 3u*w) & spmask)
                                  : ((c->gpr[4] & ~0xFFFFull) | ((sp + 3u*w) & 0xFFFFull));
                ncs.selector = (UINT16)newcs;
                c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
                c->rip = newip & ipmask;
                irqdbg_rec(4, 0, (UINT16)(c->rflags & 0xFFFFu), dbg_fcs, dbg_fip, (UINT32)(UINT16)newcs, (UINT32)c->rip);
                irqev_dlv(IRQEV_IRET_SAME, 0, (UINT16)(c->rflags & 0xFFFFu),
                          (UINT16)dbg_fcs, dbg_fip, (UINT16)newcs, (UINT32)c->rip);
                return STEP_OK;
            }

            /* RETURN TO OUTER PRIVILEGE (rpl > cpl): pop SS:eSP, switch down. */
            UINT64 newsp, newss;
            if (stack_frame_phys(c, sp + 3u*w, 2u*w, w, spmask, &fp)) {   /* §frame-once */
                newsp = frame_rd(fp, w, 0); newss = frame_rd(fp, w, 1);
            } else {
                if (!stack_probe(c, (sp+3u*w)&spmask, w) ||
                    !stack_probe(c, (sp+4u*w)&spmask, w)) return STEP_FALLBACK;
                stack_read(c, (sp+3u*w)&spmask, w, &newsp);
                stack_read(c, (sp+4u*w)&spmask, w, &newss);
            }
            /* Load the return SS at the new CPL (= rpl) with the Bochs
             * iret_protected stack-segment rules, delivered in-jit: null
             * #GP(0) / SS.RPL≠rpl #GP(sel) / fetch #GP(sel) / non-writable-data
             * #GP(sel) / SS.DPL≠rpl #GP(sel) / P=0 #SS(sel).  These are the exact
             * outer-return SS edges the same-level oracles deferred; only a paged
             * descriptor still falls back (VM re-raises). */
            vm_seg_t nss;
            {
                pmseg_res_t rss = pm_check_ss(c, (UINT16)newss, (UINT8)rpl, &nss);
                if (rss == PMSEG_FAULT)  return pm_deliver_fault(c->hv, c);
                if (rss != PMSEG_OK)     return STEP_FALLBACK;
            }

            if ((newip & ipmask) > ncs.limit) {      /* branch_far: EIP > limit → #GP(0) */
                pm_fault(13, 0);
                return pm_deliver_fault(c->hv, c);
            }
            /* commit — no fault past here */
            c->rflags = ((c->rflags & ~mask) | (newfl & mask)) | 0x2ull;
            ncs.selector = (UINT16)newcs;                                /* RPL = rpl = new CPL */
            c->seg[VM_SEG_CS] = ncs; jit_segfb_one(c, VM_SEG_CS);
            c->cpl = (UINT8)rpl;                                         /* return to outer ring → new CPL */
            c->rip = newip & ipmask;
            nss.selector = (UINT16)newss;
            BOOLEAN nss32 = vm_seg_is_32bit(nss);
            c->seg[VM_SEG_SS] = nss; jit_segfb_one(c, VM_SEG_SS);
            c->gpr[4] = nss32 ? (newsp & 0xFFFFFFFFull)
                              : ((c->gpr[4] & ~0xFFFFull) | (newsp & 0xFFFFull));
            /* null DS/ES/FS/GS whose DPL < new CPL (not a conforming code seg) —
             * the SDM validate_seg_regs step on a return to less privilege. */
            for (int s = VM_SEG_ES; s <= VM_SEG_GS; s++) {
                if (s == VM_SEG_CS || s == VM_SEG_SS) continue;
                UINT16 ar = c->seg[s].attrib;
                if ((ar & 0x80u) == 0) continue;                         /* already unusable */
                BOOLEAN cc = (ar & 0x08u) && (ar & 0x04u);               /* conforming code */
                if (!cc && (((ar >> 5) & 3u) < rpl)) { c->seg[s].selector = 0; c->seg[s].attrib = 0; jit_segfb_one(c, s); }   /* §null-clr 아님 — 무효화는 Zen 4 도 옛 base·limit 유지 (jit_engine.h) */
            }
            irqdbg_rec(5, 0, (UINT16)(c->rflags & 0xFFFFu), dbg_fcs, dbg_fip, (UINT32)(UINT16)newcs, (UINT32)c->rip);
            irqev_dlv(IRQEV_IRET_OUTER, 0, (UINT16)(c->rflags & 0xFFFFu),
                      (UINT16)dbg_fcs, dbg_fip, (UINT16)newcs, (UINT32)c->rip);
            return STEP_OK;
        }
        if (!pushf_interpretable(c)) {                       /* V86 IOPL<3 */
            /* V86 IOPL<3: IRET #GPs(0) without VME, IRETD #GPs(0) with it too (Bochs
             * iret32_stack_return_from_v86) — deliver in-jit (stack untouched).  The 16-bit
             * VME form (VIF) is the DSL `iret_rm_p` (§vme-vif); one that lands here anyway
             * (FB_IRET) stays on the VM path. */
            if (v86_iopl_gp(c) || is_iretd) { pm_fault(13, 0); return pm_deliver_fault(c->hv, c); }
            return STEP_FALLBACK;
        }
    }
    /* real mode + V86(IOPL=3): IVT-style flag + CS:IP pop. */
    g_undef_flags |= RFLAGS_IF | RFLAGS_TF;   /* IF clobbered by the post-IRET TF #DB */
    UINT32  w = is_iretd ? 4 : 2;
    BOOLEAN ssz32 = vm_seg_is_32bit(c->seg[VM_SEG_SS]);
    UINT64  spmask = ssz32 ? 0xFFFFFFFFull : 0xFFFFull;
    UINT64  sp = (ssz32 ? c->gpr[4] : (c->gpr[4] & 0xFFFFull)) & spmask;
    UINT64 newip, newcs, newfl;
    UINT32 fp;
    if (stack_frame_phys(c, sp, 3u*w, w, spmask, &fp)) {             /* §frame-once */
        newip = frame_rd(fp, w, 0); newcs = frame_rd(fp, w, 1); newfl = frame_rd(fp, w, 2);
    } else {
        if (!stack_probe(c, sp, 3u * w)) return STEP_FALLBACK;
        stack_read(c, sp,                w, &newip);
        stack_read(c, (sp + w)    & spmask, w, &newcs);
        stack_read(c, (sp + 2u*w) & spmask, w, &newfl);
    }
    UINT64 mask = RFLAGS_CF | RFLAGS_PF | RFLAGS_AF | RFLAGS_ZF | RFLAGS_SF
                | RFLAGS_TF | RFLAGS_DF | RFLAGS_OF | (1ull << 14);
    if (w == 4) mask |= (1ull << 18) | c->efl_id;   /* AC, ID (§cpu-part) */
    if (if_writable(c)) mask |= RFLAGS_IF;
    if (!(c->cr0 & 0x1u)) mask |= 0x3000ull;         /* IOPL: real mode */
    c->rflags = ((c->rflags & ~mask) | (newfl & mask)) | 0x2ull;
    c->gpr[4] = ssz32 ? ((sp + 3u*w) & spmask)
                      : ((c->gpr[4] & ~0xFFFFull) | (((sp + 3u*w) & 0xFFFFull)));
    load_seg_realmode(c, VM_SEG_CS, (UINT16)newcs);
    set_branch_rip(c, w == 4, newip);   /* §near-branch-rip: 폭 = 오퍼랜드 크기 */
    irqev_dlv(IRQEV_IRET_RM, 0, (UINT16)(c->rflags & 0xFFFFu),
              (UINT16)dbg_fcs, dbg_fip, (UINT16)newcs,
              (UINT32)(newip & (w == 4 ? 0xFFFFFFFFu : 0xFFFFu)));
#if DEBUG_MODE >= 1 && DEBUG_FREEZE
    dbg_iret_target_guard("IRET-rm", dbg_fcs, dbg_fip, (UINT32)(UINT16)newcs, (UINT32)(newip & 0xFFFFu));
#endif
    return STEP_OK;
}
static step_res_t ih_iret (jit_cpu_t *c, UINT8 ilen, UINT8 mode) { return do_iret(c, ilen, mode, FALSE); }
static step_res_t ih_iretd(jit_cpu_t *c, UINT8 ilen, UINT8 mode) { return do_iret(c, ilen, mode, TRUE);  }

/* ── ★종결자의 겹 (`flow.dsl` — 「rip 은 값이다」) ─────────────────────────────────────
 *
 * 번역 코드가 부르고, 겹은 **정본 핸들러를 그대로 부른다** — 규칙의 둘째 사본이 없다.
 *   · sync-in: `c->rip = next - ilen` = «이 명령» 의 주소 (폴트 복귀 주소이고,
 *     INT 의 밀 주소는 핸들러가 `+ilen` 으로 만든다).
 *   · 정본이 STEP_OK 면 **새 rip 이 반환값**(얼굴 `g_dsl_res2[0]`) — 번역 코드가 `IPVAL` 에 쓴다.
 *     게이트 폴트가 «안에서» 전달됐으면 그 값은 폴트 핸들러 입구다 (정본과 같다).
 *   · STEP_FALLBACK 이면 FALSE — 아무것도 안 바뀐 채 bail, JIT가 다시 하고 VM.
 * `mode` 는 c 에서 유도한다 (CS.D · PE · VM).
 * `w` 는 오퍼랜드 크기 (프레임 원소 · 먼 포인터 폭). */
extern UINT64 g_dsl_res2[2];
static UINT8 flow_mode(const jit_cpu_t *c)
{
    return (UINT8)((vm_seg_is_32bit(c->seg[VM_SEG_CS]) ? 1u : 0u)
                 | ((c->cr0 & 1u) ? 2u : 0u) | ((c->rflags & RFLAGS_VM) ? 4u : 0u));
}
/* ★★물러날 때 `c->rip` 을 **블록 진입점으로 되돌린다** (`rip0`).  sync-in 이 rip 을
 *   entry+cum[k] 로 옮겼는데, 디스패처의 bail 처리(`jit_advance_rip`)는 **가산**이라
 *   rip 이 아직 entry 라고 믿고 cum[k] 를 또 더한다 — 안 되돌리면 재실행 주소가
 *   entry+2·cum[k] 가 된다.  실측: RETF 의 외부 특권 복귀가
 *   물러나는 자리(k>0)에서 Win95 가 0137:BFF9A57C #PF 로 죽었다 (2026-09-11). */
static BOOLEAN flow_done(jit_cpu_t *c, step_res_t r, UINT64 rip0)
{
    c->jit_mode_dirty = 1u;   /* §mode-word — CS/CPL/VM 이 바뀌었을 수 있다 (far 이동은 체인 가능하다) */
    if (r != STEP_OK) { c->rip = rip0; return FALSE; }
    g_dsl_res2[0] = c->rip;
    return TRUE;
}
/* INT n / INT3 / INTO — `i = vec | ilen<<8 | kind<<16` (kind 0 · 1 · 2). */
JIT_ABI BOOLEAN jit_helper_swint(jit_cpu_t *c, UINT64 i, UINT64 next, UINT32 w)
{
    UINT8 vec = (UINT8)i, ilen = (UINT8)(i >> 8), kind = (UINT8)(i >> 16);
    UINT8 mode = flow_mode(c);
    UINT64 rip0 = c->rip;
    (void)w;
    c->rip = next - ilen;
    if (kind == 1u) return flow_done(c, ih_int3(c, ilen, mode), rip0);
    if (kind == 2u) return flow_done(c, ih_into(c, ilen, mode), rip0);
    return flow_done(c, ih_int(c, ilen, mode, vec), rip0);
}
/* IRET / IRETD — `i = ilen`, `w` 가 D 를 고른다. */
JIT_ABI BOOLEAN jit_helper_iret(jit_cpu_t *c, UINT64 i, UINT64 next, UINT32 w)
{
    UINT8 ilen = (UINT8)i, mode = flow_mode(c);
    UINT64 rip0 = c->rip;
    c->rip = next - ilen;
    return flow_done(c, (w == 4u) ? ih_iretd(c, ilen, mode) : ih_iret(c, ilen, mode), rip0);
}
/* RSM · SYSENTER · SYSEXIT — `i = ilen | kind<<8` (kind 0 RSM · 1 SYSENTER · 2 SYSEXIT; 방출 꼴 `flow_rsm` 하나를
 *   셋이 쓴다 — INT/INT3/INTO 가 겹 하나를 쓰는 것과 같은 꼴). */
JIT_ABI BOOLEAN jit_helper_rsm(jit_cpu_t *c, UINT64 i, UINT64 next, UINT32 w)
{
    UINT8 ilen = (UINT8)i, mode = flow_mode(c), kind = (UINT8)(i >> 8);
    UINT64 rip0 = c->rip;
    (void)w;
    if (kind != 0u) {
        c->rip = next - ilen;
        return flow_done(c, ih_sysenter(c, kind == 2u), rip0);
    }
    /* ★R3 ⓚ — SMM 밖의 RSM 은 모드 넷 다 #UD: 폴트를 «예약» 하고 물러난다 (calc 의 `raise` 와 같은 규약 —
     *   디스패처가 rip0 에서 전달한다; 리얼모드 IVT 도 그쪽이 한다).  정본 `ih_rsm` 은 PM 전달만 알아
     *   리얼에선 VM 으로 샜다 (tcpuctl 의 `rsm_ud`). */
    if (!smm_is_active()) { jit_raise_fault(6, -1); return FALSE; }
    c->rip = next - ilen;
    return flow_done(c, ih_rsm(c, ilen, mode), rip0);
}
/* ── ★DSL `trace(…)` — 디버깅 로그 겹 (2026-09-11) ──────────────────────────────
 * 한 줄 = 한 실행.  `id` 는 자리 번호(FNV-1a).  `c->rip` 은 **블록 진입점**이다 (번역 코드 안에서는 그게 c 의 값) —
 * 명령 자신의 주소가 필요하면 `IPVAL` 을 읽은 값을 인수로 넘긴다. */
static FILE *g_dsl_trace_f;
static void dsl_trace_close(void) { if (g_dsl_trace_f) { fflush(g_dsl_trace_f); fclose(g_dsl_trace_f); g_dsl_trace_f = NULL; } }
void jit_dsl_trace(jit_cpu_t *c, UINT32 id, UINT32 n, UINT64 v0, UINT64 v1, UINT64 v2)
{
    UINT64 v[3] = { v0, v1, v2 };
    static int en = -1; static UINT64 seq;
    if (en < 0) {
        const char *p = getenv("JIT_DSL_TRACE");
        en = (p && *p) ? 1 : 0;
        if (en) { g_dsl_trace_f = fopen(p, "w"); if (g_dsl_trace_f) atexit(dsl_trace_close); else en = 0; }
    }
    if (!en) return;
    BOOLEAN pm = !!(c->cr0 & 1u), v86 = !!(c->rflags & RFLAGS_VM);
    fprintf(g_dsl_trace_f, "%lu %08x %s cpl=%d cs=%04x:%08lx d=%d ss=%04x:%08lx d=%d fl=%06lx v=",
            (unsigned long)seq++, id, v86 ? "V86" : (pm ? "PM" : "RM"), c->cpl,
            c->seg[VM_SEG_CS].selector, (unsigned long)c->rip, vm_seg_is_32bit(c->seg[VM_SEG_CS]) ? 1 : 0,
            c->seg[VM_SEG_SS].selector, (unsigned long)c->gpr[4], vm_seg_is_32bit(c->seg[VM_SEG_SS]) ? 1 : 0,
            (unsigned long)(c->rflags & 0xFFFFFFu));
    for (UINT32 i = 0; i < n && i < 3u; i++) fprintf(g_dsl_trace_f, "%s%lx", i ? "," : "", (unsigned long)v[i]);
    fputc('\n', g_dsl_trace_f);
    if ((seq & 0xFFFu) == 0) fflush(g_dsl_trace_f);
}

/* RETF [imm16] — `i = adj | ilen<<16 | 즉치있음<<24`.
 * ★즉치의 유무는 비트 24 다 — `ilen == 3` 으로 유도하면 `66 CA imm16`(32 비트 CS, ilen 4)
 *   에서 조정 즉치가 버려진다 (실측 2026-09-11: Win95 KERNEL32 의 `retf 14h`, ESP 가 20
 *   모자라 0137:BFF9A57C #PF).  번역기(`jfg_flow_retf_*`)가 그 비트를 굽는다. */
JIT_ABI BOOLEAN jit_helper_retf(jit_cpu_t *c, UINT64 i, UINT64 next, UINT32 w)
{
    UINT8 ilen = (UINT8)(i >> 16), mode = flow_mode(c);
    UINT64 rip0 = c->rip;
    c->rip = next - ilen;
    return flow_done(c, ih_retf(c, ilen, mode, (UINT8)w, (BOOLEAN)((i >> 24) & 1u), (UINT16)(i & 0xFFFFu)), rip0);
}
/* far CALL/JMP — 직접 (`p = off`(폭 w) · `s = sel | ilen<<16`) · 간접 (`p = off | sel<<8w` —
 * `FAR` 자리가 한 접근으로 읽은 값, `i = ilen`).  둘 다 정본에는 **LOP_FARPTR** 로 간다
 * (`imm = sel<<32 | off`) — 직접/간접 두 갈래가 여기서 하나가 된다.
 * ★직접 폼의 즉치가 **둘**인 이유 (2026-09-11): ptr16:32 는 오프셋 32 + 셀렉터 16 이라
 *   값 구멍 하나에 안 실렸고, 그래서 ilen 5 를 굳혀 부르다 접두사 낀 폼을 정본으로
 *   보내고 있었다.  둘째 즉치가 셀렉터와 ilen 을 든다 — 폼 셋(ptr16:16 · ptr16:32 ·
 *   접두사)이 한 꼴이다.
 * ★모드에 따른 실행 시점 거절이 **없다** — 리얼/V86 의 32 비트 폼은 정본이 한다
 *   (`ih_callf`/`ih_jmpf` 의 리얼 팔).  모드는 번역 시점 상수라 그 자리가 아니었다. */
static BOOLEAN flow_far(jit_cpu_t *c, BOOLEAN is_call, UINT16 sel, UINT32 off,
                        UINT8 ilen, UINT64 next, UINT32 w)
{
    UINT8 mode = flow_mode(c);
    UINT64 rip0 = c->rip;
    c->rip = next - ilen;
    return flow_done(c, is_call ? ih_callf(c, ilen, mode, (UINT8)w, sel, off)
                                : ih_jmpf (c, ilen, mode, (UINT8)w, sel, off), rip0);
}
JIT_ABI BOOLEAN jit_helper_callf(jit_cpu_t *c, UINT64 p, UINT64 s, UINT64 next, UINT32 w)
{ UINT32 off = (w == 4u) ? (UINT32)p : (UINT32)(p & 0xFFFFu);
  return flow_far(c, TRUE,  (UINT16)(s & 0xFFFFu), off, (UINT8)(s >> 16), next, w); }
JIT_ABI BOOLEAN jit_helper_jmpf(jit_cpu_t *c, UINT64 p, UINT64 s, UINT64 next, UINT32 w)
{ UINT32 off = (w == 4u) ? (UINT32)p : (UINT32)(p & 0xFFFFu);
  return flow_far(c, FALSE, (UINT16)(s & 0xFFFFu), off, (UINT8)(s >> 16), next, w); }
JIT_ABI BOOLEAN jit_helper_callfi(jit_cpu_t *c, UINT64 p, UINT64 i, UINT64 next, UINT32 w)
{ UINT32 off = (w == 4u) ? (UINT32)p : (UINT32)(p & 0xFFFFu);
  return flow_far(c, TRUE,  (UINT16)(p >> (8u * w)), off, (UINT8)i, next, w); }
JIT_ABI BOOLEAN jit_helper_jmpfi(jit_cpu_t *c, UINT64 p, UINT64 i, UINT64 next, UINT32 w)
{ UINT32 off = (w == 4u) ? (UINT32)p : (UINT32)(p & 0xFFFFu);
  return flow_far(c, FALSE, (UINT16)(p >> (8u * w)), off, (UINT8)i, next, w); }

/* Allowlist-masked or no-compiled-handler entry.  Baked into the cache entry at
 * fill time so the hot dispatch is an unconditional indirect call (no per-step
 * NULL/allowlist branch); the VM steps the instruction (§5: gaps run natively). */

/* ===== int-class work-queue handlers (Bochs-referenced) ================= *
 * CMOVcc, SHLD/SHRD, XADD, CMPXCHG, BT/BTS/BTR/BTC, BSF/BSR, BSWAP, SAHF/
 * LAHF/SALC, CPUID, and the BCD/ASCII adjusts (AAA/AAS/AAM/AAD/DAA/DAS).
 * Refs: Bochs cpu/bcd.cc, shift16.cc/shift32.cc, bit16.cc.  Architecturally
 * undefined flag bits are added to g_undef_flags so the diff oracle masks them. */








/* CPUID — shares the VMEXIT path's leaf computation so it matches byte-for-byte.
 * gpr index order is RAX,RCX,RDX,RBX (= x86 reg-num 0..3). */
/* RDMSR — privileged (CPL0).  The JIT cannot execute the real RDMSR
 * from its own context, so the MSR read is routed through the backend
 * (c->hv->ops->read_msr), mirroring the hardware VM's pass-through MSR access.
 * ECX (gpr[1]) = index; the 64-bit value lands in EDX:EAX.  RDMSR at CPL>0, on
 * a backend with no read_msr, or on a backend-rejected index (#GP on silicon)
 * falls back to the VM, which raises the #GP / runs it natively. */
/* ★«자원» 쪽 한 벌 — ECX 색인의 MSR 을 EDX:EAX 로 (백엔드 먼저 · 우리 P6 모델이
 * 소유한 색인은 모델 먼저).  정본 핸들러(`ih_rdmsr`)와 번역 코드의 겹(`jit_helper_rdmsr`)이
 * 같은 함수를 부른다.  FALSE = 이 층은 모른다 (VM 이 진다 — 실리콘의
 * #GP 든 네이티브 실행이든).  권한 검사는 여기 없다. */
static BOOLEAN msr_gp(void)   /* §soft — 실리콘의 #GP(0) 를 VM 대신 JIT 이 낸다 (분류를 남긴 bail = jit_deliver_pending) */
{
    extern BOOLEAN g_vm_soft;
    if (g_vm_soft) (void)pm_fault(13, 0);
    return FALSE;
}
static BOOLEAN msr_read_ecx(jit_cpu_t *c)
{
    if (!c->hv->ops->read_msr) return FALSE;
    UINT64 val;
    /* Backend FIRST, emulated table only on rejection — the backend's MSRs are
     * the real ones (APIC base, MTRRs, SYSENTER, TSC) and must not be shadowed.
     * EXCEPT the indices our own P6 model claims: for those the backend would
     * answer with HOST state (it knows 0x79/0x8B too), so we take them first. */
    UINT32 ridx = (UINT32)c->gpr[1];
    if (msr_emu_owns(ridx)) {
        if (!msr_emu_read(ridx, &val)) return msr_gp();       /* a P6 index on the P4 (Linux reads 3Ah) */
    } else if (jit_msr_read(ridx, &val)) {
        /* §msr-handoff — the JIT's own copy (run.c) */
    } else if (!c->hv->ops->read_msr(c->hv, ridx, &val) && !msr_emu_read(ridx, &val)) {
        return msr_gp();
    }
    if (__builtin_expect(g_jrr_mode != JRR_OFF, 0)) jrr_u64(JRR_U64_MSR, ridx, &val);   /* JIT_RECORD/REPLAY */
    c->gpr[0] = (c->gpr[0] & ~0xFFFFFFFFull) | (UINT32)val;          /* eax */
    c->gpr[2] = (c->gpr[2] & ~0xFFFFFFFFull) | (UINT32)(val >> 32);  /* edx */
    return TRUE;
}
/* WRMSR — RDMSR's counterpart, routed the same way.  ECX (gpr[1]) = index;
 * the value comes from EDX:EAX (gpr[2]:gpr[0]). */
static BOOLEAN msr_write_ecx(jit_cpu_t *c)   /* EDX:EAX → MSR[ECX]; FALSE = 이 층은 모른다 */
{
    if (!c->hv->ops->write_msr) return FALSE;
    UINT64 val = (UINT32)c->gpr[0] | ((UINT64)(UINT32)c->gpr[2] << 32);  /* edx:eax */
    /* Our model gets first refusal on the indices it owns — see msr_emu_owns. */
    UINT32 widx = (UINT32)c->gpr[1];
    /* §msr-census (DBG_CLASSES=MSR): which indices does the guest ACTUALLY write?
     * The exchange format must carry the MSRs a guest can observe, and the only
     * honest way to size that list is to watch a real boot — not to mirror the
     * oracle's whole struct.  Dedupes on (index), first 64. */
    {
        static UINT32 seen[64]; static int nseen = 0;
        if (debug_class_is_on(DBG_CLS_MSR)) {   /* DBG_CLASSES=MSR */
            int dup = 0;
            for (int i = 0; i < nseen; i++) if (seen[i] == widx) { dup = 1; break; }
            if (!dup && nseen < 64) {
                seen[nseen++] = widx;
                serial_printf("[MSR-W] idx=%x val=%lx  (owned=%d)\n",
                              (UINT64)widx, val, msr_emu_owns(widx) ? 1 : 0);
            }
        }
    }
    if (msr_emu_owns(widx)) {
        if (!msr_emu_write(widx, val)) return msr_gp();
    } else if (jit_msr_write(widx, val)) {
        /* §msr-handoff — into the JIT's copy; it reaches the backend at the handoff */
    } else if (!c->hv->ops->write_msr(c->hv, widx, val) && !msr_emu_write(widx, val)) {
        return msr_gp();
    }
    return TRUE;
}
/* RDTSC — read the guest time-stamp counter into EDX:EAX.  The counter is
 * cpu_clock.c's (§guest-tsc): the hypervisor leg computes the SAME value natively
 * because the backend programs KVM with its ratio and offset, so the TSC stays
 * monotonic across the JIT<->VM boundary with no ioctl here.  Without this handler
 * every RDTSC fell back to a full VM step; a DOS-extender timing-calibration loop
 * (CauseWay) turns that into a per-iteration VM-exit storm that stalls the run.
 * Legal at any CPL unless CR4.TSD is set; a TSD-gated RDTSC at CPL>0 is #GP(0),
 * left to the VM to vector. */
static BOOLEAN tsc_read(jit_cpu_t *c)            /* TSC → EDX:EAX */
{ UINT64 tsc = gtsc_read();
  if (__builtin_expect(g_jrr_mode != JRR_OFF, 0)) jrr_u64(JRR_U64_TSC, 0x10u, &tsc);   /* JIT_RECORD/REPLAY */
  c->gpr[0] = (c->gpr[0] & ~0xFFFFFFFFull) | (UINT32)tsc;          /* eax */
  c->gpr[2] = (c->gpr[2] & ~0xFFFFFFFFull) | (UINT32)(tsc >> 32);  /* edx */
  return TRUE; }
/* ★CPUID·TSC·MSR — 번역 코드의 겹 셋.  게이트(`cpl0_gate`/`tsd_gate`)는 방출 코드가 앞에서 했고,
 * 여기는 위 «자원» 함수 그대로다.  FALSE = bail (JIT가 다시 하고 VM 이 진다).
 * `w` 는 안 읽는다 (arity-0 겹의 서명 규약, `dsl_cpuid` 와 같다). */
JIT_ABI BOOLEAN jit_helper_rdmsr(jit_cpu_t *c, UINT32 w) { (void)w; return msr_read_ecx(c); }
JIT_ABI BOOLEAN jit_helper_wrmsr(jit_cpu_t *c, UINT32 w) { (void)w; return msr_write_ecx(c); }
JIT_ABI BOOLEAN jit_helper_rdtsc(jit_cpu_t *c, UINT32 w) { (void)w; return tsc_read(c); }


/* Scalar handler-CALL recipe (mechanism A).  args[] lists the scalar arguments
 * AFTER the fixed (v=RDI, c=RSI, ilen=RDX, mode=RCX) prefix, in C-ABI order
 * (R8, R9), each a source the JIT bakes as an immediate from the decoded entry.
 * JA_END terminates.  (mem-operand sources are intentionally absent — those
 * shapes stay on the legacy ce path until the deferred MEM step.) */

/* JIT-side scalar-handler dispatch.  Returns the recipe for the scalar-ized handler
 * matching this decode (mnemonic + operand shape — shape-gating keeps polymorphic
 * mnemonics like POP/MOV from mis-packing an operand), or NULL when the JIT has no
 * scalar emit for it (the caller then ends the block and the JIT steps it).
 * Every JIT-reached handler-CALL op resolves here now, so the emitter passes the
 * recipe + the emit-time decode and bakes ilen/mode + the args as immediates — there
 * is no ce-pointer call left.  The JIT runs the ih_NAME_e wrapper instead. */
/* ★★겹의 «얼굴» 이 결과를 두는 자리 — **정의는 여기 하나**다 (div · bcd · x87ctl · lar/lsl 가 쓴다). */
UINT64 g_dsl_res2[2];
#include "jit_helper_prim.inc"   /* ★번역 코드가 부르는 손 겹 — 숨은 상태·segload */


/* 생성된 핸들러의 서명 — 풀 ABI. */
typedef step_res_t (*ih_dsl_pool_fn)(jit_cpu_t *, UINT8, UINT8, UINT8, const UINT8 *);

