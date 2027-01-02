/*
 * mmu.c — the MMU / memory base layer of the JIT CPU.
 *
 * Contents: real-mode segment load, the IOPL/IF predicates (pushf_interpretable
 * / if_writable / v86_iopl_gp), the PM/#PF fault-record + in-jit delivery
 * wrappers (pm_fault / pm_deliver_fault / pg_deliver_fault), the software TLB,
 * linear->physical translation (xlate / xlate_data) + page-spanning access,
 * descriptor fetch/writeback, the 15-byte instruction fetch, and lowered
 * register/effective-address-offset access.
 *
 * The fault-delivery wrappers call jit_deliver_intr_pm/v86, whose bodies are
 * still in jit.c (run/handlers — they move in split #4); they reach back via
 * jit_internal.h.  The seg-descriptor WALK (pm_seg_walk_* / pm_check_cs /
 * load_seg_protected_ex) likewise stays in jit.c for now — this layer records a
 * classified fault and lets the handler/run layer perform the walk.
 */
#define _GNU_SOURCE
#include "tools/hist.h"
#include <stdlib.h>                            /* getenv — JIT_NOTLB */
#include <string.h>                            /* §win0 — memset */
#include <signal.h>                            /* §win0 — 창 폴트 처리기 */
#include <sys/mman.h>                          /* §win0 — 창 예약·사상 */
#include <ucontext.h>                          /* §win0 — 폴트 문맥 */
#include "tools/debug/debug_printf.h"   /* DBG_CLASSES gates */
#include "guest/cpu/x86/jit/jit_internal.h"  /* RFLAGS_*, MMU vocab, de-static handles */
#include "tools/debug/config.h"              /* DEBUG_FREEZE — garbage-exec invariant gate */
#include "tools/serial.h"                    /* serial_printf — garbage-exec report */
#include "guest/command.h"                   /* mem_read/write*, guest_pages, GUEST_PAGE_SHIFT */
#include "guest/mmio.h"                       /* mmio_is_mmio / mmio_try_access */
#include "guest/a20.h"                    /* g_a20_mask — the A20 gate */
#include "guest/debug/wwatch.h"  /* wwatch_store — 디스크립터 A/D 쓰기도 센다 */
#include "guest/debug/trap.h"    /* §1.1 — garbage-exec 감지 시 TRAP=garbage 행동 */
#include "guest/cpu/x86/cpu_mode.h"  /* §win0 — vcpu_cpu_decide (HV_ONLY 판엔 창 없음) */

/* Real-mode segment load: selector + base = selector<<4.  Real-mode and V86
 * segments are 16-bit, so force the D/B bit (operand/address-size, SVM bit10 /
 * VMX bit14) CLEAR — otherwise a PM->V86 transition (IRETD-to-V86, V86 INT
 * delivery) leaves the prior 32-bit CS attrib, and the JIT decodes the
 * V86 16-bit code as 32-bit → garbage → wild CS.  Also pin the 64K real-mode
 * limit.  Protected-mode descriptor loads are a different beast — callers gate
 * on PE=0/V86 before using this. */
void load_seg_realmode(jit_cpu_t *c, int seg_idx, UINT16 sel)
{
    c->seg[seg_idx].selector = sel;
    c->seg[seg_idx].base     = (UINT64)sel << 4;
    if (c->rflags & RFLAGS_VM) {
        /* V86: the CPU loads EVERY v8086 segment — CS included — as a type-3
         * (expand-up RW accessed) data descriptor at DPL 3, AR=0xF3, limit 0xFFFF,
         * 16-bit byte-granular (D/B=G=0).  Forcing it here matches the VM/EVENTINJ
         * ground truth (and Bochs segment_ctrl_pro.cc, which sets exactly this in
         * its !real_mode() branch) and avoids the attrib=0 (not-present) illegal
         * state a bare IRETD-to-V86 would otherwise leave — the JemmEx ES=A000 #GP.
         * The low byte suffices for SVM (D/B@bit10) and VMX (D/B@bit14) alike. */
        c->seg[seg_idx].limit  = 0xFFFFu;
        c->seg[seg_idx].attrib = 0xF3u;
        jit_segfb_one(c, seg_idx);   /* §seg-bounds */
    }
    /* Real mode: a segment load updates ONLY base + selector; the cached AR byte
     * and segment limit are PRESERVED, NOT reset to fixed "real-mode compatible"
     * values.  That reset is an x86 myth — true only for CS on the 286/386/486;
     * on later processors loading any segment register in real mode leaves the
     * access rights and limit from the previous setting (Intel; see Bochs
     * segment_ctrl_pro.cc:163-186 "Do not modify segment limit and AR bytes when
     * in real mode" + the www.x86.org note it cites).  Forcing 0x93/0x9B + limit
     * 0xFFFF here diverged from the VM (which preserves the prior cache) — caught
     * by the full-state diff oracle on `MOV ES,[mem]` — and would also break
     * unreal/big-real mode (a >64K DS limit set via a prior PM descriptor load).
     * So in real mode leave c->seg[seg_idx].attrib and .limit untouched. */

    /* ★★그림자는 **여기서 안 켠다** (2026-09-06).  「SS 를 적재하면 인터럽트
     * 그림자」는 **명령의 성질**이지 «적재기» 의 성질이 아니다 — 적재기는 자원이라
     * 어느 명령이 부르는지 모른다.  그래서 LSS 가 그 판정을 되돌려야 했고
     * (`ih_lss` 의 old_shadow 저장·복원), 원거리 전이도 켠 뒤에 지웠다.
     * ∴ 판정은 **명령이 낸다**: `ih_mov_sreg` · `ih_pop_seg` · JIT 의 `fx->sets_shadow` (jit_fast).
     * → DESIGN-JIT §3.1 */
}

/* Real-mode-style segment addressing (base = selector<<4) applies in real
 * mode (PE=0) AND virtual-8086 mode (PE=1, RFLAGS.VM=1).  Only true protected
 * mode (PE=1, VM=0) needs descriptor loads, which are deferred — so segment
 * writes and far transfers fall back there but proceed under V86 (e.g. games
 * under EMM386). */
BOOLEAN seg_is_realmode_style(const jit_cpu_t *c)  /* de-static: jit/fpu.c */
{
    return !(c->cr0 & 0x1u) || (c->rflags & RFLAGS_VM);
}

/* PUSHF is IOPL-sensitive in virtual-8086 mode.  The JIT models only
 * the cases where it behaves as a plain flags-push — no fault, no IF
 * virtualization:
 *   - real mode (PE=0) and protected mode (PE=1, VM=0): never IOPL-sensitive.
 *   - V86 (VM=1): IOPL==3 (CR4.VME changes nothing at IOPL 3).  At IOPL<3 the
 *     CPU raises #GP(0) and the V86 monitor (EMM386/JEMMEX) emulates the
 *     instruction; with VME=1 the 16-bit forms use VIF in place of IF — the DSL
 *     procs model that (§vme-vif, 2026-12-15), the 32-bit forms still #GP(0).
 * Spec-derived — independent of any one guest's observed IOPL/VME. */
BOOLEAN pushf_interpretable(const jit_cpu_t *c)
{
    if (!(c->rflags & RFLAGS_VM)) return TRUE;          /* real / PM: plain push */
    return ((c->rflags >> 12) & 3) == 3;                /* V86: IOPL 3 — VME 는 IOPL<3 에서만 일한다 (§vme-vif) */
}

/* May an IF-modifying instruction (CLI/STI, and POPF's IF field) update IF here
 * without faulting?  Real mode: always.  V86: IOPL==3 with no VME (else #GP /
 * VIF).  PM: CPL <= IOPL (else #GP for CLI/STI; POPF just leaves IF unchanged,
 * which the POPF executor handles separately — it never faults in PM). */
BOOLEAN if_writable(const jit_cpu_t *c)
{
    if (!(c->cr0 & 0x1u)) return TRUE;                  /* real mode */
    UINT32 iopl = (UINT32)((c->rflags >> 12) & 3);
    if (c->rflags & RFLAGS_VM)                          /* V86 */
        return iopl == 3;                               /* VME 는 IOPL<3 에서만 (§vme-vif · dsl flagbits `if_writable`) */
    return (UINT32)c->cpl <= iopl;                      /* PM: tracked CPL, NOT CS.RPL
                                                         * (stale/garbage in raw-switch
                                                         * windows — fake-CPL sweep) */
}

/* Pending PM walk-classified fault (recorded by pm_fault, delivered by
 * pm_deliver_fault).  The seg-descriptor walk that records these lives in
 * jit.c (handlers/run); g_pmflt_set is read across that boundary. */
static UINT8   g_pmflt_vec;     /* pending walk-classified fault: vector      */
static UINT16  g_pmflt_err;     /*   error code (sel & 0xFFFC style, EXT=0)   */
BOOLEAN        g_pmflt_set;     /*   valid?  cleared per step + on consume    */



pmseg_res_t pm_fault(UINT8 vec, UINT16 err)
{
    g_pmflt_vec = vec; g_pmflt_err = err; g_pmflt_set = TRUE;
    return PMSEG_FAULT;
}

/* Pending #PF classified by the DATA-access walk (xlate_data) for in-jit
 * delivery — the paging twin of g_pmflt.  CR2 = faulting linear address, err =
 * the architectural error code (P/W/U/RSVD bits).  Cleared per step. */
static UINT32  g_pgflt_cr2;
static UINT16  g_pgflt_err;
BOOLEAN        g_pgflt_set;

/* Deliver the pending walk-classified fault through the guest IDT exactly as
 * the CPU would: RIP is still at the faulting instruction (fault = restart
 * semantics — every classification site runs before any state commit), the
 * error code is pushed as the lowest frame element.  Falls back to the VM when
 * the delivery path itself is unmodeled (task gate, ring change without a
 * usable TSS, paging miss on IDT/GDT/stack …) — the VM then re-executes the
 * instruction natively and raises the same fault architecturally. */
/* ★★폴트-클래스 전달의 «RF 규칙» 한 벌 — PM/V86 두 벡터링 입구 위의 공통 겹.
 *
 * Fault-class delivery asserts RF in the EFLAGS image being pushed (Bochs
 * exception.cc: fault && vector != #DB → assert_RF(); real AMD observably
 * does the same — the v86 sweep caught the missing bit in the pushed
 * frame), so the IRET-resumed retry of the faulting instruction does not
 * re-trigger an instruction breakpoint.  The handler's LIVE RF is cleared
 * again by the delivery commit; only the pushed image keeps it.  Visible
 * only through 32-bit frames (V86 / 386 gates) — a 16-bit gate's FLAGS
 * word cuts off at bit 15.  Restored on a delivery fallback (clean).
 *
 * ★★이 규칙이 `pm_deliver_fault` **안에만** 있었다 (2026-09-11 발견).  JIT 의 다른
 *   폴트 입구(`jit_deliver_fault` — 번역 코드의 `raise #GP` · `jit_raise_fault` 전부)는
 *   같은 벡터링 함수를 «직접» 불러 RF 없는 이미지를 밀었다.  tcpupriv/tcpuv86p/
 *   tcpuv86 의 스윕이 그 한 바이트(밀린 EFLAGS 의 비트 16)로 붉었고, 손 핸들러
 *   (`priv_gp` → 이 함수)로 남은 명령만 초록이었다 — clts/wbinvd/cli/sti/pushf/popf
 *   가 HEAD 에서 이미 붉었고 Y2 의 넷(lgdt lidt mov-CR hlt)이 거기 합류해 드러났다.
 *   ∴ 규칙을 한 함수로 뽑고 두 입구가 같은 것을 부른다
 *   ([[copy_the_rule_not_its_paraphrase]]). */
/* §hist — faults that mean a program went wrong: #DE · #UD in real mode and ring 3, #SS · #GP in ring 3.  Not what an OS lives on:
 *   anything in V86 (Windows' own breakpoints are an invalid instruction there), #NP (Win16 loads its segments by it), #NM, #PF (but
 *   see pg_deliver_fault: below 64 KB), and a #GP of an instruction ring 3 may not run — the monitor does those for the program. */
static BOOLEAN gp_is_service(const jit_cpu_t *c, UINT32 err)
{
    if (err & 2u) return TRUE;                                   /* INT n through a gate that is not for ring 3 */
    UINT32 lin = (UINT32)(c->seg[VM_SEG_CS].base + (UINT32)c->rip);
    for (int i = 0; i < 4; i++, lin++) {                         /* prefixes, then the opcode */
        UINT32 pa = lin;
        if (c->cr0 & 0x80000000u) {
            if (c->cr4 & 0x20u) return FALSE;                    /* PAE: not looked at */
            const UINT32 pde = mem_read32((UINT32)(c->cr3 & 0xFFFFF000u) + (lin >> 22) * 4u);
            if (!(pde & 1u)) return FALSE;
            if ((pde & 0x80u) && (c->cr4 & 0x10u)) pa = (pde & 0xFFC00000u) | (lin & 0x3FFFFFu);
            else { const UINT32 pte = mem_read32((pde & 0xFFFFF000u) + ((lin >> 12) & 0x3FFu) * 4u); if (!(pte & 1u)) return FALSE; pa = (pte & 0xFFFFF000u) | (lin & 0xFFFu); }
        }
        if (!gpa_in_ram(pa, 1)) return FALSE;
        const UINT8 op = mem_read8(pa);
        if (op == 0x66u || op == 0x67u || op == 0xF2u || op == 0xF3u || op == 0x26u || op == 0x2Eu || op == 0x36u || op == 0x3Eu || op == 0x64u || op == 0x65u) continue;
        return (op >= 0x6Cu && op <= 0x6Fu) || (op >= 0xE4u && op <= 0xE7u) || (op >= 0xECu && op <= 0xEFu)      /* IN · OUT */
            || op == 0xFAu || op == 0xFBu || op == 0xF4u || op == 0xCDu || op == 0xCCu;                          /* CLI · STI · HLT · INT */
    }
    return FALSE;
}
static void hist_fault(const jit_cpu_t *c, UINT8 vec, UINT32 d)
{
    const UINT32 mode = (c->cr0 & 1u) ? 1u : 0u;
    if (mode && ((c->rflags & RFLAGS_VM) || (c->seg[VM_SEG_CS].selector & 3u) != 3u)) return;
    if (!(vec == 0u || vec == 6u || (mode && vec >= 12u && vec <= 14u))) return;
    if (vec == 13u && gp_is_service(c, d)) return;
    hist_ev(HIST_FAULT, vec | mode << 8, (UINT32)c->rip, c->seg[VM_SEG_CS].selector, d);
}
BOOLEAN fault_deliver_rf(vcpu_t *v, jit_cpu_t *c, UINT8 vec, INT32 err)
{
    /* §seg-real — 리얼 모드 폴트(한계 밖 #GP/#SS)도 정본 깔때기가 낸다: IVT 로 (오류 코드 없음 · RF 없음).
     *   전에는 PM/V86 게이트만 불러 전달에 실패했고, 그 명령이 VM 폴백(= 갭)이 됐다. */
    hist_fault(c, vec, (UINT32)err);
    if (!(c->cr0 & 1u)) { (void)err; jit_deliver_irq(c, vec); return TRUE; }
    UINT64 old_rf = c->rflags & (1ull << 16);
    if (vec != 1u) c->rflags |= (1ull << 16);          /* #DB 만 예외 (Bochs) */
    BOOLEAN ok = (c->rflags & RFLAGS_VM)
               ? jit_deliver_intr_v86(v, c, vec, FALSE, err)  /* V86 → ring-0 monitor */
               : jit_deliver_intr_pm (v, c, vec, FALSE, err);
    if (!ok) c->rflags = (c->rflags & ~(1ull << 16)) | old_rf;
    return ok;
}

step_res_t pm_deliver_fault(vcpu_t *v, jit_cpu_t *c)
{
    if (!g_pmflt_set) return STEP_FALLBACK;
    UINT8  vec = g_pmflt_vec;
    UINT16 err = g_pmflt_err;
    g_pmflt_set = FALSE;
    return fault_deliver_rf(v, c, vec, (INT32)err) ? STEP_OK : STEP_FALLBACK;
}

/* Deliver the pending #PF (vec 14) classified by xlate_data: set CR2 to the
 * faulting linear address FIRST (the CPU writes CR2 before vectoring), then
 * vector through the guest IDT with the P/W/U error code.  PM (#PF in CPL0→CPL0
 * here) and V86 both route through the gate path; RIP stays at the faulting
 * instruction (fault = restart).  Falls back if the gate path is unmodeled. */
step_res_t pg_deliver_fault(vcpu_t *v, jit_cpu_t *c)
{
    if (!g_pgflt_set) return STEP_FALLBACK;
    UINT32 cr2 = g_pgflt_cr2;
    UINT16 err = g_pgflt_err;
    g_pgflt_set = FALSE;
    /* --- Env-gated high-address #PF trace (DBG_CLASSES=PGFLT) — B track (ViRGE video).
     * The C: .avi crash was RFMK2V writing an UNMAPPED LFB linear (CR2=0xFE066800);
     * fixed by LFB placement.  The remaining in-game D:/CD video crash may be the
     * same class.  Filter CR2 >= 0x0C000000 (above 128MB guest RAM) so demand-paging
     * #PF noise (low addresses) is excluded, leaving LFB/MMIO faults.  Dedupe. */
    if (cr2 >= 0x0C000000u) {
        if (debug_class_is_on(DBG_CLS_PGFLT)) {   /* DBG_CLASSES=PGFLT */
            static UINT32 pgf_lcr2, pgf_lip, pgf_rep;
            UINT32 fcs = (UINT32)c->seg[VM_SEG_CS].selector, fip = (UINT32)c->rip;
            if (cr2 == pgf_lcr2 && fip == pgf_lip) { pgf_rep++; }
            else {
                if (pgf_rep) { serial_printf("[PGFLT]     ... x%d\n", (UINT64)pgf_rep); pgf_rep = 0; }
                pgf_lcr2 = cr2; pgf_lip = fip;
                serial_printf("[PGFLT] cr2=%08x cs=%04x:%08x err=%04x\n",
                              (UINT64)cr2, (UINT64)fcs, (UINT64)fip, (UINT64)err);
            }
        }
    }
    /* ★§pf-inval (2026-11-30) — a page fault invalidates the TLB entries for the faulting linear address (Intel SDM
     *   vol. 3 «Operations that Invalidate TLBs and Paging-Structure Caches»).  The soft TLB serves a hit from its
     *   CACHED permissions without re-walking (§TLB — the stale translation hardware would still serve), so this is
     *   the other half: Linux fixes a write-protect fault on a PTE that is already writable (another path made it so)
     *   by doing nothing — «spurious», x86 retries on a fresh walk — and returns.  Without it the JIT re-raised the same
     *   #PF from the stale read-only entry forever: TinyCore on JIT, `__clear_user`'s rep stosd at c08e8878, cr2
     *   b7c95688 err 3 — 30 million identical faults, no shell after 20 min (HV: 45 s).  INVLPG's own invalidation
     *   (soft TLB slot · victims · this context's window · a 4 MB entry holding it). */
    tlb_invlpg_page(cr2, (BOOLEAN)(((c->cr4 >> 4) | (c->cr4 >> 5)) & 1u));   /* large pages: PSE · PAE (§pae-jit) */
    if (cr2 < 0x10000u && !(c->rflags & RFLAGS_VM)) hist_fault(c, 14, cr2);
    UINT64 saved_cr2 = c->cr2;
    c->cr2 = cr2;                                   /* CR2 written before vectoring */
    UINT64 old_rf = c->rflags & (1ull << 16);
    c->rflags |= (1ull << 16);                      /* fault-class RF assert (see pm_deliver_fault) */
    BOOLEAN ok = (c->rflags & RFLAGS_VM)
               ? jit_deliver_intr_v86(v, c, 14, FALSE, (INT32)err)
               : jit_deliver_intr_pm (v, c, 14, FALSE, (INT32)err);
    if (!ok) {                                      /* unmodeled gate → VM redo (clean) */
        c->cr2    = saved_cr2;
        c->rflags = (c->rflags & ~(1ull << 16)) | old_rf;
        return STEP_FALLBACK;
    }
    return STEP_OK;
}

/* TRUE when an IOPL-sensitive instruction (CLI/STI/PUSHF/POPF/INT n/IRET)
 * executed HERE architecturally raises #GP(0): V86 mode at IOPL<3 with
 * CR4.VME=0 (Bochs v86_redirect_interrupt tail / flag_ctrl IOPL gates — the
 * #GP the V86 monitor's emulation relies on).  VME=1 stays on the VM path
 * (redirection bitmap / VIF virtualization unmodeled).  The caller delivers
 * via pm_fault(13,0) + pm_deliver_fault with RIP unadvanced (fault). */
BOOLEAN v86_iopl_gp(const jit_cpu_t *c)
{
    if (!(c->rflags & RFLAGS_VM)) return FALSE;
    if (c->cr4 & 0x1u)            return FALSE;          /* VME → VM path */
    return ((c->rflags >> 12) & 3u) != 3u;               /* IOPL < 3 */
}


/* ---- software TLB --------------------------------------------------------
 * The JIT walks the guest page tables on EVERY access (xlate /
 * xlate_data).  That diverges from real hardware whenever guest code rewrites
 * a PTE for a page it is actively using WITHOUT an intervening TLB flush: HW
 * keeps serving the stale cached translation until INVLPG/CR3, but a re-walk
 * sees the new entry immediately.  SR/JemmEx deliberately overlap a protected-
 * mode stack with its own page table — a deep-recursion PUSH rewrites the
 * stack page's PTE (frame 0x117→0x700), and on HW the return addresses stay
 * readable through the stale TLB; re-walking, the RET reads the new (zero)
 * frame and returns to garbage (SR div#3, 2026-06-09).
 *
 * This caches linear-page → (frame, effective rw/us, the PTE/PDE addresses for
 * lazy accessed/dirty maintenance).  It is consulted by both xlate() and
 * xlate_data() so every access to a page agrees on its frame.  Invalidation,
 * deliberately, happens ONLY on the architectural flush events — a burst
 * boundary (a VM step, or a CR3/CR0/CR4 change: same condition that flushes the
 * decode cache), and INVLPG — NEVER on a PTE memory write.  That omission is
 * the whole point.  Accessed/dirty are written back exactly once per page
 * (tracked in the entry) so the dirtied-RAM the differential oracle compares is
 * byte-identical to the walk-every-time path.
 *
 * ONE exception, §AD-fresh (tlb_ad_fresh): a DEVICE-backed frame (the legacy
 * A0000-FFFFF hole / MMIO) is never served from the cached entry without first
 * re-reading its PTE.  A V86 monitor can swap such a window under the guest with
 * no flush at all — EMM386 rewrites the B8000 UMB/EMS page tables with a
 * `rep movsd` and IRETs straight back to V86 — and hardware, 86Box (whose
 * lookup cache only ever holds RAM translations) and our own hypervisor path all
 * pick the new frame up there.  RAM translations keep the stale-retention
 * behaviour above unchanged. */
/* ★★§tlb-ctx — 소프트 TLB 는 §win-ctx 맥락마다 한 벌이다 (창과 같은 맥락 번호 · `PGW_NCTX`).  값이 바뀌는 MOV CR3 가 맥락에
 *   적중하면 «지금 벌» 만 바꿔 끼운다 (`tlb_ctx_select`) — 버리지 않는다.  안 도는 벌이 낡지 않게 하는 것은 창과 같은 §ptw 감시다
 *   (안 도는 맥락의 PT 쓰기 → 그 벌·그 창에서 그 자리에서 뗀다 · `ptw_kill_other`).  프레임 사건(`tlb_flush_gpa` · 감시 W 빼기 ·
 *   §pte-watch)은 모든 벌에, 통째 비우기(`tlb_flush_xlate`)는 모든 벌을 버린다.
 *   번역 코드는 표 주소를 상수로 굽지 않는다 — `g_tlb_base`(지금 벌의 항목 배열)를 abs32 로 읽는다 (`mov r,[abs32]` · 플래그 불변).
 *   C 는 `g_tlb` (= g_tlb_base) 와 아래 매크로로 지금 벌을 본다. */
#define TLB_FRAME_NONE 0xFFFFFFFFu
#define TLB_FB_N 8192u
#define TLB_VICTIM_N 16u
#define PGW_NCTX 3u
typedef struct {
    tlb_ent_t ent[TLB_N];
    /* §tlb-frame — 프레임 «그림자» (항목마다 4 B).  `tlb_flush_gpa_range` 가 64 B 항목 대신 이것을 훑는다 (4096 × 4 = 16 KB).
     *   정본은 `ent[i].frame`·`valid`·`large` — 채움/죽임 자리마다 같이 쓴다.  죽은/대형 항목은 TLB_FRAME_NONE (역표 사슬에 없다). */
    UINT32    frame[TLB_N];
    /* 프레임 → 칸 역표 — 프레임 해시 통마다 그 해시의 프레임을 든 칸의 양방향 사슬 (칸 번호 + 1, 0 = 끝).  프레임 하나를 비우는
     *   자리(SMC 보호 켬/끔 · §pte-watch · §ptw)가 4096 칸을 훑지 않고 통 하나만 걷는다.  그림자가 바뀌는 자리는 `tlb_frame_set` 하나. */
    UINT16    fb_head[TLB_FB_N], fb_next[TLB_N], fb_prev[TLB_N];
    /* §tlb-pdi — PDE(4 MB) → 칸 역표.  산 칸마다 그 칸 태그의 PDE 번호 (TLB_PDI_NONE = 죽은 칸) 와 PDE 마다 양방향 사슬
     *   (칸 번호 + 1, 0 = 끝).  PDE 하나의 대기를 치를 때 1024 칸을 훑지 않고 그 PDE 에 든 칸만 걷는다 (Win95 틱: 훑기당
     *   지울 칸 평균 7 — bench-results/20261103-tickrate §4).  바뀌는 자리는 `tlb_pdi_set` 하나 (채움 `tlb_frame_note` ·
     *   죽임 `tlb_ent_kill` · 희생자 맞바꿈). */
    UINT16    pdi[TLB_N], pd_head[1024], pd_next[TLB_N], pd_prev[TLB_N];
    tlb_ent_t victim[TLB_VICTIM_N];                  /* §tlb-victim (아래) */
    UINT32    victim_rr;
    UINT8     used;                                  /* 통째 비우기 뒤로 지금 벌이 된 적 있다 — 아니면 빈 벌이라 «모든 벌» 사건이 건너뛴다 */
    UINT64    xgen;                                  /* 변환 세대 — 이 벌의 lin→gpa 가 바뀔 수 있는 사건마다 새 값 (벌끼리 겹치지 않는다).  run.c §gate-cache 의 열쇠 */
} tlb_set_t;
static tlb_set_t  g_tlb_sets[PGW_NCTX];
static tlb_set_t *g_ts = &g_tlb_sets[0];           /* 지금 벌 */
tlb_ent_t        *g_tlb_base = g_tlb_sets[0].ent;   /* = g_ts->ent — 번역 코드가 abs32 로 읽는다 */
#define g_tlb_frame     (g_ts->frame)
#define g_tlb_fb_head   (g_ts->fb_head)
#define g_tlb_fb_next   (g_ts->fb_next)
#define g_tlb_fb_prev   (g_ts->fb_prev)
#define TLB_PDI_NONE    0xFFFFu
#define g_tlb_victim    (g_ts->victim)
#define g_tlb_victim_rr (g_ts->victim_rr)
__attribute__((constructor)) static void tlb_sets_init(void)
{
    for (unsigned c = 0; c < PGW_NCTX; c++)
        for (UINT32 i = 0; i < TLB_N; i++) { g_tlb_sets[c].frame[i] = TLB_FRAME_NONE; g_tlb_sets[c].pdi[i] = TLB_PDI_NONE; }
    g_tlb_sets[0].used = 1u;
}
/* 지금 벌을 바꾼다 — C 의 조작이 남의 벌을 만질 때도 이것으로 잠깐 바꾼다 (vCPU 한 스레드 · 번역 코드는 그동안 안 돈다) */
static inline void tlb_set_use(tlb_set_t *s) { g_ts = s; g_tlb_base = s->ent; }
static UINT64 g_xgen_ctr;
static inline void tlb_xgen_bump(void) { g_ts->xgen = ++g_xgen_ctr; }   /* 지금 벌의 변환이 바뀌었을 수 있다 */
UINT64   tlb_xgen(void)    { return g_ts->xgen; }
unsigned tlb_set_idx(void) { return (unsigned)(g_ts - g_tlb_sets); }
/* «모든 벌» 사건 — 쓴 적 있는 벌마다 `body` 를 그 벌을 지금 벌로 두고 돌린 뒤 되돌린다 */
#define TLB_SETS_EACH(body) do { \
        tlb_set_t *const sv_ = g_ts; \
        for (unsigned c_ = 0; c_ < PGW_NCTX; c_++) { if (!g_tlb_sets[c_].used) continue; tlb_set_use(&g_tlb_sets[c_]); body; } \
        tlb_set_use(sv_); } while (0)
#define TLB_FB(f) (((f) >> 12) & (TLB_FB_N - 1u))
static inline void tlb_frame_set(UINT32 i, UINT32 f)
{
    const UINT32 old = g_tlb_frame[i];
    if (old == f) return;
    if (old != TLB_FRAME_NONE) {
        const UINT16 n = g_tlb_fb_next[i], pv = g_tlb_fb_prev[i];
        if (pv) g_tlb_fb_next[pv - 1u] = n; else g_tlb_fb_head[TLB_FB(old)] = n;
        if (n) g_tlb_fb_prev[n - 1u] = pv;
    }
    g_tlb_frame[i] = f;
    if (f != TLB_FRAME_NONE) {
        UINT16 *h = &g_tlb_fb_head[TLB_FB(f)];
        g_tlb_fb_prev[i] = 0; g_tlb_fb_next[i] = *h;
        if (*h) g_tlb_fb_prev[*h - 1u] = (UINT16)(i + 1u);
        *h = (UINT16)(i + 1u);
    }
}
/* 프레임 `frame` 을 든 칸마다 `body` (칸 번호 `i_`) — 몸이 그 칸을 죽여도 된다 (다음을 먼저 읽는다). */
#define TLB_FRAME_EACH(frame, i_, body) do { \
        for (UINT32 q_ = g_tlb_fb_head[TLB_FB(frame)]; q_; ) { \
            const UINT32 i_ = q_ - 1u; q_ = g_tlb_fb_next[i_]; \
            if (g_tlb_frame[i_] == (frame)) { body; } \
        } } while (0)
/* §tlb-pdi — 칸 i 의 PDE 사슬 소속을 p 로 (TLB_PDI_NONE = 뺀다) */
static inline void tlb_pdi_set(UINT32 i, UINT32 p)
{
    tlb_set_t *const s = g_ts;
    const UINT32 old = s->pdi[i];
    if (old == p) return;
    if (old != TLB_PDI_NONE) {
        const UINT16 n = s->pd_next[i], pv = s->pd_prev[i];
        if (pv) s->pd_next[pv - 1u] = n; else s->pd_head[old] = n;
        if (n) s->pd_prev[n - 1u] = pv;
    }
    s->pdi[i] = (UINT16)p;
    if (p != TLB_PDI_NONE) {
        UINT16 *h = &s->pd_head[p];
        s->pd_prev[i] = 0; s->pd_next[i] = *h;
        if (*h) s->pd_prev[*h - 1u] = (UINT16)(i + 1u);
        *h = (UINT16)(i + 1u);
    }
}
/* PDE `pdi_` 에 든 칸마다 `body` (칸 번호 `i_`) — 몸이 그 칸을 죽여도 된다 (다음을 먼저 읽는다) */
#define TLB_PDI_EACH(pdi_, i_, body) do { \
        for (UINT32 q_ = g_ts->pd_head[(pdi_)]; q_; ) { \
            const UINT32 i_ = q_ - 1u; q_ = g_ts->pd_next[i_]; \
            body; \
        } } while (0)
/* ── ★§tlb-victim — 희생자 TLB (QEMU 식, 2026-09-18 사용자 결정) ─────────────────────────────────────
 *
 * 직접 사상의 «별칭» 미스(뜨거운 페이지 몇 개가 같은 칸을 다툰다 — Win3.1 공명전: 1024 → 4096 으로 키워도 2.2 → 1.0 % 만
 * 줄었다)를 빠른 길을 «한 바이트도 안 건드리고» 싼 미스로 바꾼다: 채움이 산 4K 항목을 덮을 때 그 항목을 여기 밀어 넣고,
 * 미스(`tlb_lookup`)는 페이지 워크 «전» 에 여기서 찾는다 — 있으면 주 칸과 맞바꾼다 (페이지 워크 ≈ 300 사이클 → 조회 16).
 * ★수명은 주 TLB 와 같다: 전체 비우기 → 전부 죽음, 프레임 비우기(백킹/perm 변경) → 그 프레임을 든 희생자도 죽음.  되살린
 *   항목은 곧바로 `tlb_ad_fresh` 를 지난다(주 항목과 같은 규약).  태그(tag_rs…)는 파생값 그대로 복사 — WP 가 바뀌면
 *   전체 비우기라 낡은 값이 살 수 없다.  대형(4M) 항목은 안 넣는다 (프레임 스캔 대상도 아니다). */
UINT64 g_tlb_victim_hits, g_tlb_victim_puts;   /* §mem-stat 이 창 델타로 찍는다 */
static inline void tlb_victim_kill_all(void)
{ for (UINT32 i = 0; i < TLB_VICTIM_N; i++) g_tlb_victim[i].valid = 0; }
static inline void tlb_victim_kill_frame(UINT32 lo, UINT32 hi_excl)   /* [lo, hi) 프레임 */
{ for (UINT32 i = 0; i < TLB_VICTIM_N; i++) if (g_tlb_victim[i].valid && g_tlb_victim[i].frame >= lo && g_tlb_victim[i].frame < hi_excl) g_tlb_victim[i].valid = 0; }
BOOLEAN tlb_victim_has(UINT32 pg)   /* §mem-stat — 「이 미스는 희생자가 받을 것인가」 (분류용, 상태 불변) */
{ for (UINT32 i = 0; i < TLB_VICTIM_N; i++) if (g_tlb_victim[i].valid && g_tlb_victim[i].tag == pg) return TRUE; return FALSE; }
/* 채움 «전» — 덮일 항목이 살아 있고 다른 페이지면 희생자로 */
static inline void tlb_victim_put(const tlb_ent_t *t, UINT32 newpg)
{
    if (!t->valid || t->large || t->tag == newpg) return;
    g_tlb_victim[g_tlb_victim_rr] = *t;
    g_tlb_victim_rr = (g_tlb_victim_rr + 1u) & (TLB_VICTIM_N - 1u);
    g_tlb_victim_puts++;
}
/* §tlb-cross — 이 세대 카운터는 «게스트가 아키텍처적으로 TLB 를 버렸다» 는 사건을
 * 다른 엔진에 알리는 유일한 통로다.  하이브리드에는 TLB 가 둘 있다: 이 소프트 TLB
 * 와 KVM(하드웨어, VPID 태그) 것.  INVLPG·MOV CR3 를 JIT 에서 처리하면 여기만
 * 비고 하드웨어 쪽은 낡은 변환을 계속 들고 있다가, 다음 VM 왕복에서 그 낡은
 * 프레임으로 읽는다 — 값은 결정적인데 «TLB 항목이 그때까지 살아남았나» 는 확률이라
 * 확률적 실패로 나온다 (Win95 1차 부팅 CONFIGMG, 2026-08-19).  kvm.c 가 VM 진입
 * 직전에 이 값을 보고 자기 쪽 TLB 를 비운다. */
static inline void tlb_ent_kill(tlb_ent_t *t);   /* §tlb-tags — 아래 */
UINT64 g_tlb_flush_gen;
UINT64 g_tlb_flush_n_all, g_tlb_flush_n_gpa, g_tlb_flush_n_range;   /* §fast 계측 — JIT_STATS 하트비트가 창 델타로 찍는다 (비우기 폭풍 감지) */
/* §pte-watch — 쓰기 금지된 PTE 프레임 (`g_pte_framebits`).  불변식: 항목의 wgen == g_pte_gen 이면 그 PTE 프레임의 비트가
 *   서 있다.  비트를 끄는 곳은 둘 — 세대를 함께 올리는 `pte_watch_release` 와, 장치 항목이 전부 죽는 전체 비우기.
 *   ★칸 수 제한 없음: 예전 32 칸 목록은 차면 새 VRAM 사상이 영영 느린 입구로 갔다 (18marine 안내문 속도 0.65,
 *   비움은 전체 비우기뿐이라 오래 켠 세션일수록 찼다). */
UINT32 g_pte_gen = 1;
UINT8 *g_pte_framebits = NULL;               /* dcache_ensure 가 할당 */
UINT64 g_pte_prot_n_mark;                    /* 새로 금지한 프레임 수 (계측) */
static inline BOOLEAN pte_frame_prot(UINT32 frame)
{
    UINT32 f = frame >> 12;
    return g_pte_framebits && f < (g_dc_maxline >> 5) && (g_pte_framebits[f >> 3] & (1u << (f & 7)));
}
/* §smc-guard 2 단계 — 블록이 있는 페이지 (jit_smcguard.inc 가 세운다).  NULL = 꺼짐. */
static inline BOOLEAN sg_frame_prot(UINT32 frame)
{
    UINT32 f = (frame & g_a20_mask) >> 12;
    return g_sg_protbits && f < (g_dc_maxline >> 5) && (g_sg_protbits[f >> 3] & (1u << (f & 7)));
}
/* ★★§win0 — 게스트 선형 창 (DESIGN-JIT-RING0 · 정본 = B2, 링 0 VM 안 · win_init).
 *
 * 링 0 VM 의 위쪽 절반에 게스트 선형 4 GB 를 비추는 창 셋을 두고 (0 감독자 · 1 사용자 = CPL3·V86 · 2 PG=0 항등, ring0.c `r0_win_*`),
 * 빠른 길의 접근을 `gs:[rsi]` 로 낸다 (창 = GS base, 모드마다).  창은 «TLB» 다 — 사상은 소프트 TLB 태그가 정해지는 자리에서
 * 같이 정하고, 수명은 변환 사건과 같다.  폴트는 VM 안 #PF (`win_vm_fault`): 채울 수 있으면 붙이고 그 명령을 다시, 아니면
 * 착지로 (`jrcxz` 가 탔을 때의 상태 — [rsp] = 게스트 ECX · RSI = lin | 게이트<<32 · RDI = TLB 항목).
 * ★창은 VM 안에서만 쓴다 — VM 을 못 세우면(JIT_RING0=0 · /dev/kvm 없음) 창 없이 소프트웨어 TLB 꼬리로 돈다. */
UINT8  g_win_on;
UINT64 g_win_base;
/* 창이 켜졌다 = 링 0 VM 안이다 (사상 = PTE · 폴트 = VM 안 #PF · 꼬리 = gs 접두).  jit_engine.h·드라이버가 GS base 전환에 본다. */
UINT8  g_win_vm;
/* 모드 워드 → 그 모드의 창 (GS base).  창을 가르는 비트는 PG(7)·CPL3(5) 둘뿐이라 `JIT_WIN_GS_IX(m)` = (m >> 5) & 5 로 짚는다 —
 *   0·1 = PG 꺼짐 (항등 창) · 4 = PG 감독자 · 5 = PG 사용자 (2·3 은 안 쓴다).  맥락 전환(`pgw_select`)은 4·5 두 칸만 쓴다
 *   (256 칸 표를 다시 채우면 식은 캐시 줄 수십 개를 밟았다 — 전환 한 번 ~800 tsc). */
UINT64 g_win_gs[8];                                    /* 7 = §zdw ZD 창 (꺼진 판은 사용자 창) */
UINT64 g_win_gs_cur;                                    /* 지금 GS base (VM 진입이 싣는다) */
/* ★§zdw (docs/cpu/DESIGN-SHADOW-PT.md §9) — ZD 창: 맥락 c 의 사용자 창을 «거울» 로 공유하는 창 (r0 창 7 + c).  아래 16 페이지
 *   (선형 0–64 KB) 만 비어 있다 — ZD 부류 (한계 ≤ JIT_ZDW_LIMMAX) 의 «하한 아래» 는 다 거기라, ZD ∧ CPL3 ∧ PG 블록은 ES·SS·DS 창 접근의 하한
 *   게이트를 안 내고 그 칸의 폴트가 대신한다 (처리기가 RSI 상위를 «게이트 실패» 로 적어 정본 느린 길 `mem_get` 이 정확히 판정).
 *   JIT_ZDW=0 이 대조군 (ZD 블록이 예전처럼 게이트 · 사용자 창). */
UINT8  g_zdw_on;
UINT64 g_zdw_low;                                       /* ZD 창 «아래 페이지» 폴트 (게이트 실패로 적어 착지) */
extern int r0_win_mirror(unsigned src, unsigned dst, unsigned mlo);
static inline unsigned pgw_kz(unsigned c) { return 7u + c; }
extern int  ring0_enabled(void);
extern UINT64 r0_win_base(unsigned k);
extern int  r0_win_map(unsigned k, UINT32 lpg, const void *hostpg, int writable);
extern void r0_win_unmap(unsigned k, UINT32 lpg);
extern void r0_win_clear(unsigned k);
static UINT8   g_win_bits[(1u << 20) / 8u];            /* 1 bit / 선형 페이지: 붙어 있다 */
static UINT32  g_win_nmapped;
UINT64 g_win_maps, g_win_unmaps, g_win_resets, g_win_map_fail;
/* ★영구 폴트 자리 (DESIGN-JIT-RING0 §3.4) — «영구» 사유(SMC 보호 페이지에 쓰기 · 장치 · 못 붙이는 백킹 · 세그 게이트 실패)로
 *   폴트한 자리는 «첫 폴트에서» 창 꼬리를 TLB 꼬리로 물러서기로 고친다 (`win_patch_site` · 스텁은 jit.c §win-fallback).
 *   근거: 장치 경로 한 번 ≈ 60~90 틱(perfcase 라운드 2)인데 폴트 왕복은 그 몇 배다 — 잘못 고친 대가는 소프트웨어 TLB 검사(기준 길)뿐.
 *   채움 폴트(첫 접근 · A/D)는 다음부터 창이 맞으니 고치지 않는다.  다시 번역되면 다시 배운다. */

static void win_unmap_page(UINT32 lpg)
{
    if (!(g_win_bits[lpg >> 3] & (1u << (lpg & 7)))) return;
    g_win_bits[lpg >> 3] &= (UINT8)~(1u << (lpg & 7));
    g_win_nmapped--; g_win_unmaps++;
    r0_win_unmap(2, lpg);
}
static void win_flush_all(void)
{
    if (!g_win_on || !g_win_nmapped) return;
    r0_win_clear(2);
    memset(g_win_bits, 0, sizeof g_win_bits);
    g_win_nmapped = 0; g_win_resets++;
}
/* [lo, hi) 프레임을 비추는 창 페이지를 뗀다.  PG=0 이라 선형 = 물리 — 별칭은 A20 하나뿐이다 (비트 20 을 뒤집은 쪽). */
static void win_flush_frames(UINT64 lo, UINT64 hi)
{
    if (!g_win_on || !g_win_nmapped) return;
    if (hi > (1ull << 32)) hi = 1ull << 32;
    for (UINT64 f = lo & ~0xFFFull; f < hi; f += 0x1000u) {
        win_unmap_page((UINT32)(f >> 12));
        win_unmap_page((UINT32)((f ^ 0x100000u) >> 12));
    }
}
static void win_note_identity(tlb_ent_t *t)
{
    const UINT32 lpg = t->tag;
    if (g_win_bits[lpg >> 3] & (1u << (lpg & 7))) return;
    if (!(t->fast & TLB_FAST_R) || !t->hostpg) return;
    if (r0_win_map(2, lpg, t->hostpg, (t->fast & TLB_FAST_W) ? 1 : 0)) { g_win_map_fail++; return; }   /* 백킹 제약 없음 (GPA 로 비춘다) */
    g_win_bits[lpg >> 3] |= (UINT8)(1u << (lpg & 7));
    g_win_nmapped++; g_win_maps++;
}
/* ★★§win-pg — PG=1 창 두 벌.  0 = 감독자 · 1 = 사용자 (CPL3 · V86).
 *   창은 «TLB» 다 — 게스트 페이지 표가 아니라 거기서 뽑은 변환의 캐시.  그래서:
 *   · 사상은 소프트 TLB 의 태그가 정해지는 한 자리(`tlb_tags_refresh`)에서 같이 정한다 — 읽기 = tag_rs/ru 가 그 페이지,
 *     쓰기 = tag_ws/wu 가 그 페이지 (A/D·U/S·R/W·WP·SMC 보호·RO 백킹이 이미 접혀 있다).  규칙을 둘째 자리에 적지 않는다.
 *   · 수명은 변환 사건과 같다: `tlb_flush_xlate` (CR3 · INVLPG · PG/WP · CR4 · …) = 두 창 통째로 · 프레임 사건(백킹 · 보호)은
 *     역사상 목록으로 그 프레임만 · `tlb_ad_fresh` 의 «다시 걸으라» 죽임 = 그 선형 페이지만.
 *   · 직접 사상 퇴출(다른 페이지가 TLB 칸을 가져감)은 무효화가 아니다 — 창 페이지는 남는다 (변환은 아직 맞다, 큰 TLB 와 같다).
 *   · 폴트: 처리기가 먼저 그 자리의 TLB 항목으로 붙여 보고(붙으면 그 명령을 다시), 안 되면 착지로 — 자리 고침은 폴트 «종류» 로
 *     (`win_fault_kind`). */
/* §pae-jit · §ptw-pae — 모드 표지와 «PDE 단위» (아래 §ptw 머리 설명) */
UINT8 g_mmu_pae;
static UINT8 g_ptw_pae_on = 1;
static inline UINT32 ptw_unit(UINT32 lpg)          { return g_mmu_pae ? lpg >> 9 : lpg >> 10; }             /* 선형 페이지 → PDE 단위 */
static inline UINT32 ptw_unit_lpg(UINT32 u, UINT32 i) { return g_mmu_pae ? (u << 9) | i : (u << 10) | i; }   /* 단위 u 의 PT 칸 i */
static inline UINT32 ptw_cr3_key(UINT32 cr3)       { return cr3 & (g_mmu_pae ? 0xFFFFFFE0u : 0xFFFFF000u); }
#define PGW_LIST_MAX 262144u                           /* 창 전부 합 — ★§win-list (12-10 · 대조 벤치 J1): 32768 은 XP 7-Zip -mx5 작업 영역 (~180 MB · 감독자·사용자 창에 두 줄씩) 에 모자라 10 초에 ~280 번 넘쳐 창을 통째로 비우고 초당 ~90 만 번 다시 붙였다.  목록 1 MB · 훑기는 드물다 */
/* ★★§win-ctx (B4 2 단계) — CR3 «맥락» 마다 창 한 쌍.  값이 바뀌는 MOV CR3 는 소프트 TLB 만 비우고 창은 GS base 를 바꿔 끼운다
 *   (`tlb_cr3_switch`).  안 도는 맥락의 창이 낡지 않게 하는 것은 §ptw 감시다 — 그 맥락의 PD/PT 쓰기는 «그 자리에서» 그 창에서
 *   뗀다 (지금 맥락은 대기 — 아키텍처상 맥락 전환 자체가 비우기 사건이라 둘이 안 부딪힌다).  맥락이 모자라면 LRU 를 비운다. */
static inline unsigned pgw_k(unsigned c, unsigned u) { return c ? 3u + 2u * (c - 1u) + u : u; }   /* r0 창 번호 (2 = 항등) */
UINT8  g_win_pg_on;
/* ★§win-large (§shadow-pt 2 단계 · 12-06) — 큰 페이지 (PSE 4 MB · PAE 2 MB) 의 4 KB 조각도 창에 붙인다 («합성 섀도» — 조각마다 창 PTE 한 줄 ·
 *   열쇠 없음).  무효화: PDE 쓰기 = §ptw 대기 → 칸 보관 (열쇠 없으니 한 줄씩 뗌) · INVLPG (PSE|PAE) = 그 페이지가 든 칸 중 큰 조각을 붙인 칸
 *   (`g_pgw_lg` 비트) 을 통째로 뗀다 · 프레임 사건은 역사상 그대로 (조각은 4 KB 프레임).  `JIT_WIN_LARGE=0` = 예전처럼 창 밖 (대조군). */
static UINT8  g_win_lg_on = 1;
static UINT8  g_pgw_lg[2u * PGW_NCTX + 1u][2048u / 8u];   /* 창별 · 2 MB 칸별: 큰 조각을 붙인 적 있다 */
UINT64 g_pgw_lg_maps, g_pgw_lg_invlpg;
UINT64 g_pgw_base[2];                                  /* 지금 맥락의 감독자 · 사용자 창 */
static UINT32 *g_pgw_map[2u * PGW_NCTX + 1u];          /* r0 창 번호별 · 선형 페이지별: 0 = 없음 · 프레임 | 1 (읽기) | 2 (쓰기) */
static unsigned g_pgw_cur;                             /* 지금 맥락 */
static UINT32  g_pgw_cr3[PGW_NCTX] = { ~0u, ~0u, ~0u };   /* 맥락의 CR3 (~0 = 빈 칸 · 지금 맥락은 떠날 때 적는다) */
static UINT64  g_pgw_lru[PGW_NCTX], g_pgw_tick;
UINT64 g_pgw_sw_hit, g_pgw_sw_miss, g_pgw_sw_evict;
static UINT8  *g_pgw_fbits;                            /* 프레임별 «어느 창이 비춘 적 있다» (전체 비우기 때 지운다) */
static UINT32 *g_pgw_list, g_pgw_list_n;               /* (창 << 20 | 선형 페이지) — 붙인 것 전부 (낡은 줄은 훑을 때 버린다) */
static UINT32  g_pgw_n;
/* 프레임 → 창 페이지 역사상 (프레임마다 두 칸, 값 = (창 << 20 | 선형 페이지) + 1).  프레임 사건(`tlb_flush_gpa` — SMC 보호 ·
 *   뱅크 · 백킹)이 목록 전체를 훑지 않게 한다 — §win-ctx 로 창이 전환을 넘어 살면서 목록이 늘 크다.  두 칸이 넘친 프레임만
 *   (`g_pgw_rov`) 목록을 훑는다. */
static UINT32 *g_pgw_rev;
static UINT8  *g_pgw_rov;
static inline void pgw_rev_add(UINT32 f, UINT32 e)
{
    UINT32 *r = &g_pgw_rev[(UINTN)f * 2u];
    if (!r[0]) r[0] = e; else if (!r[1]) r[1] = e; else g_pgw_rov[f >> 3] |= (UINT8)(1u << (f & 7));
}
static inline void pgw_rev_del(UINT32 f, UINT32 e)
{
    UINT32 *r = &g_pgw_rev[(UINTN)f * 2u];
    if (r[0] == e) r[0] = 0; else if (r[1] == e) r[1] = 0;
}
static UINT8 g_tlb_wp;                                /* CR0.WP — 채움 시점 값 (`tlb_set_wp`) */
/* ★창 폴트의 «종류» (DESIGN-JIT-RING0 §3.4) — 자리를 고치는 기준은 횟수가 아니라 종류다.
 *   WF_FILL  일시: TLB 항목 없음 · A/D 미기록 — 착지가 채우면 다음부터 창이 맞는다.
 *   WF_GUEST 게스트 의미: 세그 게이트 실패 · 페이지 권한(U/S · R/W · WP) — 게스트 예외로 가는 길, 몇 번이 나든 처리기·착지의 몫.
 *   WF_OURS  우리 구현: 장치 · 코드 페이지 쓰기(SMC 보호) · 프레임 빠른 비트 없음(ROM 등) · 큰 페이지 · 못 붙이는 백킹 —
 *            원래 빨라야 할 접근을 구현상 폴트로 받은 것 → 발견 즉시 그 자리를 TLB 꼬리로 고친다. */
enum { WF_FILL, WF_GUEST, WF_OURS };
enum { WO_DEV, WO_CODE, WO_FRAME, WO_LARGE, WO_BACK, WO_N };
static UINT64  g_wf_kind[3], g_wf_ours[WO_N], g_wf_guest[2];   /* guest: 0 세그 게이트 · 1 페이지 권한 */
static unsigned g_wf_last_why;   /* §stub2 — 마지막 WF_OURS 의 갈래 (스텁 폴트 계수) */
static unsigned win_fault_kind(const tlb_ent_t *ft, UINT32 fpg, BOOLEAN wr, BOOLEAN user, BOOLEAN paging)
{
    unsigned why;
    /* ★§pse-split — «페이징 항목인가» 는 `pte_a || large` 다: 4 MB 조각은 PTE 가 없어 `pte_a = 0` 이다.  전에는 그것을 «아직 안 채움»
     *   으로 읽어 큰 페이지 접근이 «늘» 채움 → 느린 짝 → 창은 여전히 비어 다음 접근도 VM 안 #PF 였다 (TinyCore 느린 구간: 5 초에
     *   창 폴트 1480 만 · 전부 채움 — JIT_STATS=link · R0_PROF 표본의 36 % 가 r0_pf_entry).  이제 우리 사정 (큰 페이지) 으로 가서
     *   자리를 창 아닌 판으로 고친다 — 조각은 TLB 꼬리에서 빠른 길을 탄다. */
    if (!ft->valid || ft->tag != fpg || (BOOLEAN)!!(ft->pte_a || ft->large) != paging) { g_wf_kind[WF_FILL]++; return WF_FILL; }
    if (paging && ((user && !ft->us) || (wr && !ft->rw && (user || g_tlb_wp)))) { g_wf_kind[WF_GUEST]++; g_wf_guest[1]++; return WF_GUEST; }
    if (!ft->accessed || (wr && !ft->dirty)) { g_wf_kind[WF_FILL]++; return WF_FILL; }
    why = !ft->hostpg ? WO_DEV : (wr && ft->region) ? WO_CODE : (ft->large && !g_win_lg_on) ? WO_LARGE
        : (!(ft->fast & TLB_FAST_R) || (wr && !(ft->fast & TLB_FAST_W))) ? WO_FRAME : WO_BACK;
    g_wf_kind[WF_OURS]++; g_wf_ours[why]++; g_wf_last_why = why;
    return WF_OURS;
}
static unsigned win_fault_segfail(void) { g_wf_kind[WF_GUEST]++; g_wf_guest[0]++; return WF_GUEST; }
UINT64 g_pgw_maps, g_pgw_unmaps, g_pgw_resets, g_pgw_frame_scans, g_pgw_overflow, g_pgw_map_fail;
static void pgw_unmap(unsigned k, UINT32 lpg)
{
    const UINT32 m = g_pgw_map[k][lpg];
    if (!m) return;
    pgw_rev_del(m >> 12, ((k << 20) | lpg) + 1u);
    g_pgw_map[k][lpg] = 0; g_pgw_n--; g_pgw_unmaps++;
    r0_win_unmap(k, lpg);
}
/* ══ ★§shadow-pt 1 단계 (docs/cpu/DESIGN-SHADOW-PT.md) — 창의 2 MB 칸마다 «PDE 값» 을 열쇠로 PT 를 보관한다 ════════════════════
 *   지금 맥락의 창 k 의 칸 h (= 선형 페이지 >> 9) 에 붙은 PT 는 열쇠 `g_pgw_akey[k][h]` (그 PT 를 채운 걷기의 PDE: 프레임 | U/S | R/W | 1)
 *   하나에서만 채운다 — 다른 열쇠로 채우려 하면 지금 PT 를 «보관» 하고 그 열쇠의 보관 PT 를 붙이거나 빈 칸에서 시작한다.
 *   PDE 대기 (값이 바뀐 PDE) 를 치를 때도 칸의 PT 를 하나씩 떼지 않고 통째로 보관한다 → PDE 가 옛 값으로 돌아오면 다시 붙인다.
 *   보관 PT 가 낡지 않게: 그 게스트 PT 프레임은 §ptw 가 감시하는 동안만 보관하고 (감시를 풀거나 못 믿으면 버린다), 그 프레임 쓰기는
 *   보관 PT 의 그 칸을 «바로» 지운다 (안 쓰이는 PT 라 대기가 필요 없다) · 프레임 사건 (SMC 보호 · 장치 · W 빼기) 은 역사상이 보관 칸도
 *   짚는다 (값 = PKREF).  붙이기는 §ptw 를 믿을 때만 · 그 PDE 에 대기가 없을 때만. */
#define PGW_PK_N 512u                                   /* ring0.c R0W_PK_N 과 같게 */
typedef struct { void *pt; UINT32 key; UINT16 h; UINT8 k, used; UINT16 n; UINT64 lru; UINT32 map[512]; } pgw_pk_t;
static pgw_pk_t *g_pk;
static unsigned  g_pk_used;
static unsigned  g_pk_top;                               /* 쓰인 칸의 위 끝 (훑기 상한 — 보관 PT 는 보통 몇 개뿐이다) */
static UINT64    g_pk_tick;
static UINT32   *g_pgw_akey[2u * PGW_NCTX + 1u];        /* 창별 · 2 MB 칸별 열쇠 (0 = 없음) */
static unsigned  g_pk_batch; static BOOLEAN g_pk_flush;
UINT64 g_pk_parks, g_pk_hits, g_pk_miss, g_pk_evict, g_pk_unkeyed, g_pk_ptkill, g_pk_drops;
#define PKREF(s, i) (0x80000000u | ((UINT32)(s) << 9) | (UINT32)(i))
extern void    *r0_win_pt_detach(unsigned k, unsigned h, unsigned *n);
extern int      r0_win_pt_attach(unsigned k, unsigned h, void *pt, unsigned n);
extern unsigned r0_win_ptn(unsigned k, unsigned h);
extern int      r0_pt_put(void *pt, unsigned idx, const void *hostpg, int writable);
extern void     r0_pt_zero(void *pt, unsigned idx);
extern void     r0_win_pt_free(void *pt);
extern void     r0_win_tlbflush(void);
static inline BOOLEAN ptw_active(void);
static BOOLEAN ptw_frame_ctx(UINT32 frame, unsigned c);
static BOOLEAN ptw_park_prep(unsigned k, UINT32 h);
static inline unsigned pgw_ctx_of(unsigned k) { return k < 2u ? 0u : (k - 3u) / 2u + 1u; }
static void pk_flush_now(void) { if (g_pk_batch) g_pk_flush = TRUE; else { r0_win_tlbflush(); g_pk_flush = FALSE; } }
static void pk_batch_end(void) { if (--g_pk_batch == 0u && g_pk_flush) { r0_win_tlbflush(); g_pk_flush = FALSE; } }
/* 보관 칸 하나를 지운다 */
static void pk_entry_kill(unsigned s, unsigned i)
{
    pgw_pk_t *p = &g_pk[s];
    const UINT32 m = p->map[i];
    if (!m) return;
    pgw_rev_del(m >> 12, PKREF(s, i));
    p->map[i] = 0; p->n--;
    r0_pt_zero(p->pt, i);
}
/* 보관 PT 하나를 버린다 (페이지는 풀로) */
static void pk_free(unsigned s)
{
    pgw_pk_t *p = &g_pk[s];
    if (!p->used) return;
    for (unsigned i = 0; i < 512u; i++) if (p->map[i]) { pgw_rev_del(p->map[i] >> 12, PKREF(s, i)); p->map[i] = 0; }
    r0_win_pt_free(p->pt);
    p->pt = NULL; p->used = 0; p->n = 0; g_pk_used--; g_pk_drops++;
}
static void pk_top_fix(void) { while (g_pk_top && !g_pk[g_pk_top - 1u].used) g_pk_top--; }
static void pk_free_all(void) { if (g_pk_used) for (unsigned s = 0; s < g_pk_top; s++) pk_free(s); g_pk_top = 0; }
static void pk_free_ctx(unsigned c) { if (g_pk_used) for (unsigned s = 0; s < g_pk_top; s++) if (g_pk[s].used && pgw_ctx_of(g_pk[s].k) == c) pk_free(s); pk_top_fix(); }
/* 게스트 PT 프레임 f 의 칸 [i0, i1] 쓰기 — 그 프레임을 열쇠로 든 보관 PT 의 해당 칸을 바로 지운다 */
static void pk_pt_write(UINT32 f, UINT32 i0, UINT32 i1)
{
    if (!g_pk_used) return;
    for (unsigned s = 0; s < g_pk_top; s++) {
        pgw_pk_t *p = &g_pk[s];
        if (!p->used || (p->key >> 12) != f) continue;
        const UINT32 half = g_mmu_pae ? 0u : (p->h & 1u);      /* §ptw-pae — PAE PT 는 칸 512 개 = 창 칸 하나 */
        for (UINT32 i = i0; i <= i1; i++) if ((i >> 9) == half && p->map[i & 511u]) { pk_entry_kill(s, i & 511u); g_pk_ptkill++; }
    }
}
/* 창 k 의 칸 h 를 보관한다 (열쇠가 있고 그 PT 프레임을 감시 중이면) — 아니면 칸의 붙은 줄을 하나씩 뗀다.  창 TLB 비우기는 `pk_flush_now` */
static void pgw_park(unsigned k, UINT32 h)
{
    UINT32 *const ak = &g_pgw_akey[k][h];
    const UINT32 key = *ak;
    *ak = 0;
    g_pgw_lg[k][h >> 3] &= (UINT8)~(1u << (h & 7));          /* §win-large — 칸이 빈다 (보관이든 한 줄씩이든) */
    if (!r0_win_ptn(k, h)) return;
    if (!key || !ptw_active() || !ptw_frame_ctx(key & ~0xFFFu, pgw_ctx_of(k)) || !ptw_park_prep(k, h)) {
        for (UINT32 i = 0; i < 512u; i++) if (g_pgw_map[k][(h << 9) | i]) pgw_unmap(k, (h << 9) | i);
        g_pk_unkeyed++;
        return;
    }
    unsigned s = PGW_PK_N;
    if (g_pk_used < PGW_PK_N) { for (s = 0; s < PGW_PK_N && g_pk[s].used; s++) ; }
    else {                                                   /* 꽉 찼다 — 가장 오래 안 붙인 것을 버린다 */
        UINT64 best = ~0ull;
        for (unsigned i = 0; i < PGW_PK_N; i++) if (g_pk[i].lru < best) { best = g_pk[i].lru; s = i; }
        pk_free(s); g_pk_evict++;
    }
    unsigned n = 0;
    void *pt = r0_win_pt_detach(k, h, &n);
    pgw_pk_t *p = &g_pk[s];
    p->pt = pt; p->key = key; p->h = (UINT16)h; p->k = (UINT8)k; p->used = 1; p->n = 0; p->lru = ++g_pk_tick;
    if (s + 1u > g_pk_top) g_pk_top = s + 1u;
    (void)n;
    for (UINT32 i = 0; i < 512u; i++) {                            /* 장부 줄을 다 훑는다 (링 0 줄 수에 기대지 않는다) */
        const UINT32 lpg = (h << 9) | i, m = g_pgw_map[k][lpg];
        p->map[i] = m;
        if (!m) continue;
        pgw_rev_del(m >> 12, ((k << 20) | lpg) + 1u); pgw_rev_add(m >> 12, PKREF(s, i));
        g_pgw_map[k][lpg] = 0; g_pgw_n--; p->n++;
    }
    g_pk_used++; g_pk_parks++;
    pk_flush_now();
}
/* 창 k 의 선형 페이지 lpg 를 열쇠 key 로 채우기 전 — 칸의 열쇠가 다르면 지금 PT 를 보관하고 그 열쇠의 보관 PT 를 붙인다 */
static void pgw_attach_key(unsigned k, UINT32 lpg, UINT32 key)
{
    const UINT32 h = lpg >> 9;
    if (g_pgw_akey[k][h] == key) return;
    if (g_pgw_akey[k][h] || r0_win_ptn(k, h)) pgw_park(k, h);
    for (unsigned s = 0; s < g_pk_top; s++) {
        pgw_pk_t *p = &g_pk[s];
        if (!p->used || p->k != k || p->h != h || p->key != key) continue;
        if (g_pgw_list_n + p->n > PGW_LIST_MAX) { pk_free(s); break; }   /* 목록이 모자라면 붙이지 않고 버린다 (드물다) */
        if (r0_win_pt_attach(k, h, p->pt, p->n)) { pk_free(s); break; }
        for (UINT32 i = 0, left = p->n; i < 512u && left; i++) {    /* 보관 줄 수를 다 옮기면 멈춘다 */
            const UINT32 m = p->map[i], l2 = (h << 9) | i;
            if (!m) continue;
            pgw_rev_del(m >> 12, PKREF(s, i)); pgw_rev_add(m >> 12, ((k << 20) | l2) + 1u);
            g_pgw_map[k][l2] = m; g_pgw_n++; g_pgw_list[g_pgw_list_n++] = (k << 20) | l2;
            p->map[i] = 0; left--;
        }
        p->pt = NULL; p->used = 0; p->n = 0; g_pk_used--; g_pk_hits++; pk_top_fix();
        g_pgw_akey[k][h] = key;
        return;
    }
    g_pk_miss++;
    g_pgw_akey[k][h] = key;
}
static void win_pg_flush_all(void)
{
    for (unsigned c = 0; c < PGW_NCTX; c++) if (c != g_pgw_cur) g_pgw_cr3[c] = ~0u;   /* §win-ctx — 맥락 전부 버린다 */
    if (!g_win_pg_on) { g_pgw_list_n = 0; return; }
    pk_free_all();                                                             /* §shadow-pt — 보관 PT 먼저 (역사상을 하나씩 지운다) */
    for (unsigned k = 0; k < 2u * PGW_NCTX + 1u; k++) if (g_pgw_akey[k]) memset(g_pgw_akey[k], 0, 2048u * sizeof(UINT32));
    memset(g_pgw_lg, 0, sizeof g_pgw_lg);                                      /* §win-large */
    if (!g_pgw_n) { g_pgw_list_n = 0; return; }
    for (unsigned c = 0; c < PGW_NCTX; c++) { r0_win_clear(pgw_k(c, 0)); r0_win_clear(pgw_k(c, 1)); }
    for (UINT32 i = 0; i < g_pgw_list_n; i++) {
        const UINT32 k = g_pgw_list[i] >> 20, lpg = g_pgw_list[i] & 0xFFFFFu, m = g_pgw_map[k][lpg];
        if (m) { UINT32 f = m >> 12; g_pgw_fbits[f >> 3] = 0; g_pgw_rov[f >> 3] = 0; g_pgw_rev[(UINTN)f * 2u] = g_pgw_rev[(UINTN)f * 2u + 1u] = 0; g_pgw_map[k][lpg] = 0; }
    }
    g_pgw_list_n = 0; g_pgw_n = 0; g_pgw_resets++;
}
/* 목록 훑기 — 넘친 프레임(역사상 두 칸 밖)의 [lo, hi) 를 떼고 낡은 줄을 걷는다.  lo == hi = 압축만 */
static void win_pg_scan_frames(UINT64 lo, UINT64 hi)
{
    UINT32 j = 0;
    if (lo != hi) g_pgw_frame_scans++;
    for (UINT32 i = 0; i < g_pgw_list_n; i++) {
        const UINT32 e = g_pgw_list[i], k = e >> 20, lpg = e & 0xFFFFFu, m = g_pgw_map[k][lpg];
        if (!m) continue;                                   /* 낡은 줄 — 버린다 */
        if ((UINT64)(m & ~0xFFFu) >= lo && (UINT64)(m & ~0xFFFu) < hi) { pgw_unmap(k, lpg); continue; }
        g_pgw_list[j++] = e;
    }
    g_pgw_list_n = j;
}
/* [lo, hi) 프레임을 비추는 창 페이지를 뗀다 (모든 창) — 역사상으로, 넘친 프레임만 목록을 훑는다. */
static void win_pg_flush_frames(UINT64 lo, UINT64 hi)
{
    BOOLEAN scan = FALSE;
    if (!g_win_pg_on) return;
    if (lo == hi) { win_pg_scan_frames(0, 0); return; }
    if (!g_pgw_n && !g_pk_used) return;
    if (hi > (1ull << 32)) hi = 1ull << 32;
    for (UINT64 a = lo & ~0xFFFull; a < hi; a += 0x1000u) {
        const UINT32 f = (UINT32)(a >> 12);
        if (!(g_pgw_fbits[f >> 3] & (1u << (f & 7)))) continue;
        if (g_pgw_rov[f >> 3] & (1u << (f & 7))) { scan = TRUE; continue; }
        for (unsigned s2 = 0; s2 < 2u; s2++) {
            const UINT32 e = g_pgw_rev[(UINTN)f * 2u + s2];
            if (e & 0x80000000u) pk_entry_kill((e >> 9) & 0x3FFFFu, e & 511u);   /* §shadow-pt — 보관 칸 */
            else if (e) pgw_unmap((e - 1u) >> 20, (e - 1u) & 0xFFFFFu);
        }
    }
    if (scan) {
        win_pg_scan_frames(lo, hi);
        for (unsigned s_ = 0; s_ < g_pk_top; s_++)                 /* §shadow-pt — 넘친 프레임은 보관 PT 도 훑는다 */
            if (g_pk[s_].used) for (unsigned i_ = 0; i_ < 512u; i_++) { const UINT32 m_ = g_pk[s_].map[i_]; if (m_ && (UINT64)(m_ & ~0xFFFu) >= lo && (UINT64)(m_ & ~0xFFFu) < hi) pk_entry_kill(s_, i_); }
        for (UINT64 a = lo & ~0xFFFull; a < hi; a += 0x1000u) { const UINT32 f = (UINT32)(a >> 12); g_pgw_rov[f >> 3] &= (UINT8)~(1u << (f & 7)); }
    }
}
/* §ptw — 이 프레임을 쓰기 가능으로 비춘 창 페이지를 읽기 전용으로 (사상은 남긴다: 변환은 그대로다).  소프트 TLB 에서 퇴출된
 *   페이지도 창에는 남아 있으므로 항목이 아니라 목록을 훑는다. */
static void win_pg_ro_one(UINT32 k, UINT32 lpg, UINT32 frame, const void *hp)
{
    const UINT32 m = g_pgw_map[k][lpg];
    if (!(m & 2u) || (m & ~0xFFFu) != frame) return;
    if (!hp || r0_win_map(k, lpg, hp, 0)) { pgw_unmap(k, lpg); return; }
    g_pgw_map[k][lpg] = m & ~2u;
}
/* §shadow-pt — 보관 칸 하나를 읽기 전용으로 (붙지 않은 PT 라 invlpg 가 없다) */
static void pk_entry_ro(unsigned s, unsigned i, UINT32 frame, const void *hp)
{
    pgw_pk_t *p = &g_pk[s];
    const UINT32 m = p->map[i];
    if (!(m & 2u) || (m & ~0xFFFu) != frame) return;
    if (!hp || r0_pt_put(p->pt, i, hp, 0)) { pk_entry_kill(s, i); return; }
    p->map[i] = m & ~2u;
}
static void win_pg_ro_frame(UINT32 frame)
{
    const UINT32 f = frame >> 12;
    if (!g_win_pg_on || (!g_pgw_n && !g_pk_used) || !(g_pgw_fbits[f >> 3] & (1u << (f & 7)))) return;
    const void *hp = mem_fast_hostptr(frame, FALSE);
    if (g_pgw_rov[f >> 3] & (1u << (f & 7))) {
        for (UINT32 i = 0; i < g_pgw_list_n; i++) win_pg_ro_one(g_pgw_list[i] >> 20, g_pgw_list[i] & 0xFFFFFu, frame, hp);
        for (unsigned s_ = 0; s_ < g_pk_top; s_++)
            if (g_pk[s_].used) for (unsigned i_ = 0; i_ < 512u; i_++) pk_entry_ro(s_, i_, frame, hp);
        return;
    }
    for (unsigned s2 = 0; s2 < 2u; s2++) {
        const UINT32 e = g_pgw_rev[(UINTN)f * 2u + s2];
        if (e & 0x80000000u) pk_entry_ro((e >> 9) & 0x3FFFFu, e & 511u, frame, hp);   /* §shadow-pt */
        else if (e) win_pg_ro_one((e - 1u) >> 20, (e - 1u) & 0xFFFFFu, frame, hp);
    }
}
/* `tlb_ad_fresh` 가 항목을 «다시 걸으라» 로 죽였다 — 그 선형 페이지의 창 사상도 낡았다. */
static void win_pg_unmap_lin_ctx(unsigned c, UINT32 lpg)
{
    if (!g_win_pg_on || !g_pgw_n) return;
    pgw_unmap(pgw_k(c, 0), lpg); pgw_unmap(pgw_k(c, 1), lpg);
}
static void win_pg_unmap_lin(UINT32 lpg) { win_pg_unmap_lin_ctx(g_pgw_cur, lpg); }
/* 태그가 정해졌다 — 창 사상을 맞춘다.  페이징 4K 항목만 (PG=0 항등은 `win_note_identity`). */
static BOOLEAN ptw_pdi_pending(UINT32 pdi);
static void win_pg_note(tlb_ent_t *t)
{
    const UINT32 lpg = t->tag, pa = t->tag << 12;
    const BOOLEAN back = t->hostpg && (!t->large || g_win_lg_on);   /* VM 은 GPA 로 비추므로 백킹 제약이 없다 · §win-large */
    /* §shadow-pt — 열쇠 = 이 변환을 낸 PDE (프레임 | U/S | R/W | 1).  §ptw 를 믿고 그 PDE 에 대기가 없을 때만 — 대기가 있으면 칸의
     *   PT 가 옛 PDE 의 것일 수 있다 — 열쇠 붙은 PT 를 보관하고 이 칸은 «열쇠 없이» 채운다 (열쇠 없는 칸은 보관하지 않고 하나씩 뗀다).
     *   PTE 주소의 프레임이 PDE 의 프레임과 다를 때 (걷기 뒤 PDE 가 바뀌었다) 도 같다.  §ptw 를 못 믿으면 열쇠 없이 예전처럼 붙인다.
     *   (붙이지 않고 넘기면 접근마다 창 폴트 → 폴트 종류가 자리를 영구 물러서기로 고친다.) */
    UINT32 key = 0; BOOLEAN hold = FALSE, kdone = FALSE;   /* 열쇠는 사상을 «바꿀» 때만 센다 — 이 함수는 태그가 정해질 때마다 (초당 수백만) 불린다 */
    for (unsigned u = 0; u < 2u; u++) {
        const unsigned k = pgw_k(g_pgw_cur, u);                /* §win-ctx — 지금 맥락의 창 */
        const UINT32 tr = u ? t->tag_ru : t->tag_rs, tw = u ? t->tag_wu : t->tag_ws;
        const UINT32 want = (back && tr == pa) ? (t->frame | 1u | (tw == pa ? 2u : 0u)) : 0u;
        UINT32 cur = g_pgw_map[k][lpg];
        if (want == cur) continue;
        if (!want) { pgw_unmap(k, lpg); continue; }
        if (!kdone) {
            kdone = TRUE;
            if (t->large) hold = TRUE;                         /* §win-large — 큰 조각은 열쇠 없이 (PT 가 없다) */
            else if (ptw_active()) {
                const UINT32 pde = mem_read32(t->pde_a);
                if (ptw_pdi_pending(ptw_unit(lpg)) || (pde & ~0xFFFu) != (t->pte_a & ~0xFFFu)) hold = TRUE;
                else key = (pde & 0xFFFFF006u) | 1u;
            }
        }
        if (hold && g_pgw_akey[k][lpg >> 9]) { pgw_park(k, lpg >> 9); cur = g_pgw_map[k][lpg]; }   /* 열쇠 붙은 PT 는 보관 · 이 칸은 열쇠 없이 (보관 안 함) */
        if (key && g_pgw_akey[k][lpg >> 9] != key) {
            pgw_attach_key(k, lpg, key);
            cur = g_pgw_map[k][lpg];
            if (want == cur) continue;
        }
        /* PTE 한 줄 (덮어쓰기 = 권한·프레임 바꾸기).  목록이 차면 낡은 줄을 걷고, 그래도 차면 통째로 */
        if (!cur && g_pgw_list_n >= PGW_LIST_MAX) { win_pg_flush_frames(0, 0); if (g_pgw_list_n >= PGW_LIST_MAX) { g_pgw_overflow++; win_pg_flush_all(); } }
        if (r0_win_map(k, lpg, t->hostpg, (want & 2u) ? 1 : 0)) { g_pgw_map_fail++; if (cur) pgw_unmap(k, lpg); continue; }
        if (!cur) { g_pgw_n++; g_pgw_list[g_pgw_list_n++] = (k << 20) | lpg; pgw_rev_add(want >> 12, ((k << 20) | lpg) + 1u); }
        else if ((cur ^ want) & ~0xFFFu) { pgw_rev_del(cur >> 12, ((k << 20) | lpg) + 1u); pgw_rev_add(want >> 12, ((k << 20) | lpg) + 1u); }
        g_pgw_map[k][lpg] = want; g_pgw_maps++;
        if (t->large) { g_pgw_lg[k][(lpg >> 9) >> 3] |= (UINT8)(1u << ((lpg >> 9) & 7)); g_pgw_lg_maps++; }   /* §win-large */
        g_pgw_fbits[(t->frame >> 12) >> 3] |= (UINT8)(1u << ((t->frame >> 12) & 7));
    }
}
extern UINT8 *g_win_bail2[8], *g_win_bail2np[8];   /* 물러서기 스텁 (jit.c §win-fallback · 4..7 = §zdw 판) */
/* ★§ring0 B2 — VM 안 #PF (ring0.c `r0_pf_entry` → `r0_pf_c` → 여기).
 *   꼬리는 RSI 에 창 주소를 안 더한다 — RSI = lin | 게이트<<32 그대로 (창 = GS base).  착지로 보낼 때 `pop rcx` 가 이미 돌았으므로 게스트 ECX
 *   를 다시 쌓는다.  뜨거운 자리 = 자리 nop8 머리 → `call rel32` (§win-fallback 스텁, 아레나 안).  0 = 처리했다 (iretq). */
typedef struct { UINT64 r15, r14, r13, r12, rbp, rbx, r11, r10, r9, r8, rdi, rsi, rdx, rcx, rax, err, rip, cs, rflags, rsp, ss; } win_frame_t;
UINT64 g_winvm_faults, g_winvm_retry, g_winvm_land, g_winvm_patched, g_winvm_patch_bad, g_winvm_badsite;
/* VM 꼬리: 자리 nop8 (머리 5 = 고침 자리 · 끝 3 = 착지 rel24 — §win-land) · [pop rcx (1) — §win-np 면 없다] · 폴트 자리 명령 (재료 ·
 *   손 조각 본문의 첫 명령 — gs).  폴트 RIP 는 그 명령이다 (`jit_win_site_tail` 이 바로 앞의 꼬리를 찾는다). */
extern UINT8 *jit_win_site_tail(UINT8 *rip, BOOLEAN *np_out);
static void win_patch_site_vm(UINT8 *rip, unsigned v)
{
    BOOLEAN np = FALSE;
    UINT8 *t = jit_win_site_tail(rip, &np);
    UINT8 *stub = np ? g_win_bail2np[v & 7u] : g_win_bail2[v & 7u];
    if (!stub || !t) { g_winvm_patch_bad++; return; }
    const INT64 rel = (INT64)(UINTN)stub - (INT64)(UINTN)(t + 5);
    if (rel != (INT64)(INT32)rel) { g_winvm_patch_bad++; return; }
    const INT32 r32 = (INT32)rel;
    UINT8 b[5]; b[0] = 0xE8; memcpy(b + 1, &r32, 4);                   /* call rel32 → 물러서기 스텁 (nop8 머리 · 착지 rel24 는 남는다) */
    memcpy(t, b, 5u);
    if (!np) t[8] = 0x90;                                              /* pop rcx → nop: 스텁이 RCX 를 되돌리고 nop8 끝으로 `ret` */
    rip[0] = 0x3E;                                                     /* §mat-hole — 폴트 자리 명령 gs → ds (스텁이 호스트 포인터를 그대로 넘긴다) */
    g_winvm_patched++;
}
static int win_vm_fault(win_frame_t *f, UINT64 cr2)
{
    const UINT64 base0 = r0_win_base(0), stride = r0_win_base(1) - base0;
    const unsigned k = (unsigned)((cr2 + (16ull << 30) - base0) / stride);
    if (k > 3u * PGW_NCTX) return 1;
    const UINT64 base = r0_win_base(k);
    /* §win-ctx — 창 번호 → (맥락, 사용자).  GS 는 언제나 지금 맥락을 짚으므로 다른 맥락의 창 폴트는 없어야 한다 — 나면 착지로.
     *   §zdw — ZD 창 (7 + c) 은 맥락 c 의 사용자 창 거울: 채움은 그 사용자 창에 (PT 를 공유하니 ZD 창에 같이 보인다). */
    const BOOLEAN zw = (k >= pgw_kz(0));
    const unsigned wc = zw ? k - pgw_kz(0) : (k < 2u) ? 0u : (k == 2u) ? g_pgw_cur : (k - 3u) / 2u + 1u, wu = zw ? 1u : (k < 2u) ? k : (k - 3u) & 1u;
    const unsigned kf = zw ? pgw_k(wc, 1u) : k;
    BOOLEAN zlow = FALSE;
    const BOOLEAN wr = (f->err & 2u) != 0;
    const UINT64 rsi = f->rsi;                                        /* lin | 게이트<<32 */
    const UINT32 lpg = (UINT32)rsi >> 12;
    unsigned kind;
    g_winvm_faults++;
    if (cr2 < base) kind = win_fault_segfail();                       /* 창 아래 — 세그 게이트 실패 */
    else if (zw && ((cr2 - base) >> 12) < JIT_ZDW_TRAP_PG) {
        /* §zdw — ZD 창의 비운 아래 페이지 (선형 0–64 KB): ZD 하한 아래일 수 있다 — 게이트 실패로 적는다 (RSI 상위 = 1…1, ZD 게이트의 실패값과
         *   같은 꼴).  착지 · 느린 짝은 상위 ≠ 0 이면 일반 길 (`mem_get` — 세그 → 페이지 순서 그대로) 로 간다: 하한 아래면 #GP/#SS, 아니면
         *   (FS 등 다른 세그 · 한계 위 64 KB 안) 그대로 접근.  자리는 안 고친다 (게스트 의미 폴트). */
        zlow = TRUE; g_zdw_low++;
        f->rsi |= 0xFFFFFFFF00000000ull;
        kind = win_fault_segfail();
    } else {
        const UINT32 fpg = (UINT32)((cr2 - base) >> 12) & 0xFFFFFu;    /* 폴트한 «그» 페이지 (걸침이면 둘째) */
        tlb_ent_t *ft = &g_tlb[TLB_IDX(fpg)];
        if (k == 2u) {                                                /* PG=0 항등 */
            if (ft->valid && ft->tag == fpg && !ft->pte_a) {
                win_note_identity(ft);
                if ((g_win_bits[fpg >> 3] & (1u << (fpg & 7))) && (!wr || (ft->fast & TLB_FAST_W))) { g_winvm_retry++; return 0; }
            }
        } else if (wc == g_pgw_cur && ft->valid && ft->tag == fpg && (ft->pte_a || (ft->large && g_win_lg_on))) {   /* §win-large */
            win_pg_note(ft);
            const UINT32 m = g_pgw_map[kf][fpg];
            if (m && (!wr || (m & 2u))) { g_winvm_retry++; return 0; }
        }
        kind = (k == 2u || wc == g_pgw_cur) ? win_fault_kind(ft, fpg, wr, k != 2u && wu, k != 2u) : WF_FILL;
    }
    {   /* §stub2 — 창 스텁 안의 폴트는 느린 짝으로 (자리 표가 k 를 준다) */
        extern int jit_stub2_fault(UINT64 *rip, UINT64 *rsp, UINT64 *r11, UINT64 *rdi, UINT64 rsi, int segfail, unsigned why);
        const int r_ = jit_stub2_fault(&f->rip, &f->rsp, &f->r11, &f->rdi, f->rsi, (int)(cr2 < base || zlow), kind == WF_OURS ? 8u + g_wf_last_why : kind);
        if (r_ >= 0) return r_; }
    {   /* §x87-land — x87/SIMD 창 자리는 공용 착지 (자리 표 = fp-site 줄) · 우리 사정이면 고침 스텁으로 바꿔 낀다 */
        extern int jit_x87_win_fault(UINT64 *rip, UINT64 *rdi, UINT64 *r11, int ours);
        if (jit_x87_win_fault(&f->rip, &f->rdi, &f->r11, kind == WF_OURS)) return 0; }
    /* 착지로 — «jrcxz 가 탔을 때» 의 상태: [rsp] = 게스트 ECX · RSI = lin | 게이트 · RDI = 항목.
     *   ★§win-frag — 그 상태가 옳은 것은 폴트가 앞 구멍 «바로 뒤» (재료 · 손 조각 본문의 첫 명령) 일 때뿐이다 — 조각 중간이면 부수효과 뒤라
     *   착지의 «처음부터» 가 틀린다.  ★§win-land — 착지 주소도 그 꼬리(nop8)에서 읽으므로 꼬리가 없으면 갈 곳이 없다: 죽는다. */
    UINT8 *tail_;
    {   BOOLEAN np_;
        if (!(tail_ = jit_win_site_tail((UINT8 *)(UINTN)f->rip, &np_))) {
            g_winvm_badsite++;
            serial_printf("[jit] ★§win-frag: 앞 구멍 바로 뒤가 아닌 창 폴트 rip=%lx cr2=%lx — 착지를 모른다\n", f->rip, cr2);
            extern void jit_strict_die_ext(const char *what, const char *why);
            jit_strict_die_ext("§win-land", "창 폴트 자리에 꼬리(nop8)가 없다");
        } }
    {   const UINT64 land = (UINT64)(UINTN)jit_win_land(tail_), rip = f->rip;
        f->rsp -= 8; *(UINT64 *)(UINTN)f->rsp = f->rcx;
        f->rdi = (UINT64)(UINTN)&g_tlb[TLB_IDX(lpg)];
        f->rip = land;
        g_winvm_land++;
        if (kind == WF_OURS) {
            extern BOOLEAN jit_win_site_patch(UINT8 *gs, unsigned v);   /* §win-site (jit.c) — 자리 전용 판정, 못 지으면 공용 스텁 */
            extern int jit_stkproc_win_fault(UINT64 rip);               /* §stkproc — proc 안이면 proc 은 안 고치고 부른 블록 자리를 비창 판으로 */
            const unsigned v_ = (wr ? 2u : 0u) | ((k != 2u && wu) ? 1u : 0u) | (zw ? 4u : 0u);   /* §zdw — ZD 창 자리는 하한 표시 판 */
            if (jit_stkproc_win_fault(rip)) { }
            else if (jit_win_site_patch((UINT8 *)(UINTN)rip, v_)) g_winvm_patched++;
            else win_patch_site_vm((UINT8 *)(UINTN)rip, v_);
        }
    }
    return 0;
}
/* ★정본 (2026-10-03) — 창은 링 0 VM 이 서면 켠다 (B2: gs 접두 꼬리 · VM 안 #PF).
 *   VM 이 없으면(JIT_RING0=0 · 못 세움) 창도 없다 — VM 밖 창(단계 0·A)은 지웠다. */
void win_init(void)
{
    extern int (*g_r0_pf_hook)(void *f, UINT64 cr2);
    /* HV 로 부팅해도 창은 연다 — 실행 중 JIT 로 바꿀 수 있다 (§engine-live).  TEST_ENGINE 의 HV 레그(골든)만 닫는다. */
    {   extern int testengine_cpu(void);
        if (testengine_cpu() >= 0 && vcpu_cpu_decide(NULL) != VCPU_CPU_JIT_ONLY) { serial_printf("[jit] §win0: TEST_ENGINE HV 레그 — 창을 안 연다 (골든에 안 닿게)\n"); return; } }
    if (!ring0_enabled()) { serial_printf("[jit] §win0: 링 0 VM 이 없다 — 창 없이 돈다\n"); return; }
    for (unsigned c = 0; c < PGW_NCTX; c++)
        for (unsigned u = 0; u < 2u; u++) {
            const unsigned k = pgw_k(c, u);
            g_pgw_map[k] = (UINT32 *)calloc(1u << 20, sizeof(UINT32)); if (!g_pgw_map[k]) return;
            g_pgw_akey[k] = (UINT32 *)calloc(2048u, sizeof(UINT32)); if (!g_pgw_akey[k]) return;   /* §shadow-pt */
        }
    g_pk = (pgw_pk_t *)calloc(PGW_PK_N, sizeof *g_pk); if (!g_pk) return;
    g_pgw_fbits = (UINT8 *)calloc((1u << 20) / 8u, 1);
    g_pgw_rov   = (UINT8 *)calloc((1u << 20) / 8u, 1);
    g_pgw_rev   = (UINT32 *)calloc((size_t)(1u << 20) * 2u, sizeof(UINT32));
    g_pgw_list  = (UINT32 *)calloc(PGW_LIST_MAX, sizeof(UINT32));
    if (!g_pgw_fbits || !g_pgw_rov || !g_pgw_rev || !g_pgw_list) return;
    g_win_base = r0_win_base(2); g_pgw_base[0] = r0_win_base(0); g_pgw_base[1] = r0_win_base(1);
    g_win_gs[0] = g_win_gs[1] = g_win_base; g_win_gs[4] = g_pgw_base[0]; g_win_gs[5] = g_pgw_base[1];
    g_win_gs[2] = g_win_gs[3] = g_win_base; g_win_gs[6] = g_pgw_base[0];   /* (안 쓰는 칸) */
    {   const char *zw = getenv("JIT_ZDW");
        g_zdw_on = (UINT8)!(zw && *zw == '0');
        for (unsigned c = 0; c < PGW_NCTX && g_zdw_on; c++)
            if (r0_win_mirror(pgw_k(c, 1u), pgw_kz(c), JIT_ZDW_TRAP_PG)) g_zdw_on = 0;
        g_win_gs[7] = g_zdw_on ? r0_win_base(pgw_kz(0)) : g_pgw_base[1];
        serial_printf("[jit] §zdw: ZD 창 %s — ZD ∧ CPL3 ∧ PG 블록은 하한 게이트 없음 · 선형 0–64 KB 가 폴트로 대신 (JIT_ZDW=0 대조군)\n",
                      g_zdw_on ? "켬" : "끔"); }
    g_win_gs_cur = g_win_gs[0];
    g_r0_pf_hook = (int (*)(void *, UINT64))win_vm_fault;
    g_win_vm = 1; g_win_pg_on = 1; g_win_on = 1;
    {   const char *e = getenv("JIT_WIN_LARGE"); g_win_lg_on = !(e && *e == '0');
        serial_printf("[jit] §win-large: 큰 페이지 조각 창 %s (JIT_WIN_LARGE=0 대조군)\n", g_win_lg_on ? "켬" : "끔"); }
    atexit(win_report);
    serial_printf("[jit] §win-vm: 켬 — 창이 링 0 VM 안 (감독자 %lx · 사용자 %lx · 항등 %lx) · 꼬리 = gs 접두\n",
                  g_pgw_base[0], g_pgw_base[1], g_win_base);
}
void win_stats_delta(void)
{
    static UINT64 p[7];
    const UINT64 v[7] = { g_win_maps, g_win_resets, g_pgw_maps, g_pgw_unmaps, g_pgw_resets, g_pgw_frame_scans, g_win_unmaps };
    if (!g_win_on) return;
    {   static UINT64 q[5];
        extern UINT64 g_winvm_site_own, g_winvm_site_dk[4];
        static UINT64 q2[4];
        serial_printf("[jit] Δ §win-vm: VM 안 폴트 %lu (다시 %lu · 착지 %lu) · 자리 고침 %lu (전용 판정 %lu · 장치 갈래 저장 %lu · 읽기 %lu · RMW %lu · 모양 아님 %lu)\n",
                      g_winvm_faults - q[0], g_winvm_retry - q[1], g_winvm_land - q[2], g_winvm_patched - q[3],
                      g_winvm_site_own - q2[0], g_winvm_site_dk[0] - q2[1], g_winvm_site_dk[1] - q2[2], g_winvm_site_dk[2] - q2[3], g_winvm_patch_bad - q[4]);
        q[0] = g_winvm_faults; q[1] = g_winvm_retry; q[2] = g_winvm_land; q[3] = g_winvm_patched; q[4] = g_winvm_patch_bad;
        q2[0] = g_winvm_site_own; q2[1] = g_winvm_site_dk[0]; q2[2] = g_winvm_site_dk[1]; q2[3] = g_winvm_site_dk[2]; }
    if (g_zdw_on) { static UINT64 qz; serial_printf("[jit] Δ §zdw: ZD 창 아래 칸 폴트 %lu\n", g_zdw_low - qz); qz = g_zdw_low; }
    {   static UINT64 qm, qi, qo, ql;   /* §win-large */
        if (g_pgw_lg_maps != qm || g_pgw_lg_invlpg != qi || g_pgw_overflow != qo || g_wf_ours[WO_LARGE] != ql)
            serial_printf("[jit] Δ §win-large: 큰 조각 붙임 %lu · INVLPG 칸 뗌 %lu · 큰 페이지 자리 고침 %lu | 창 목록 넘침 %lu\n",
                          g_pgw_lg_maps - qm, g_pgw_lg_invlpg - qi, g_wf_ours[WO_LARGE] - ql, g_pgw_overflow - qo);
        qm = g_pgw_lg_maps; qi = g_pgw_lg_invlpg; qo = g_pgw_overflow; ql = g_wf_ours[WO_LARGE]; }
    serial_printf("[jit] Δ §win0 항등: 붙임 %lu · 뗌 %lu · 리셋 %lu | §win-pg: 붙임 %lu · 뗌 %lu · 통째 비우기 %lu · 프레임 훑기 %lu · 지금 %u\n",
                  v[0] - p[0], v[6] - p[6], v[1] - p[1], v[2] - p[2], v[3] - p[3], v[4] - p[4], v[5] - p[5], (UINT64)g_pgw_n);
    for (unsigned i = 0; i < 7u; i++) p[i] = v[i];
    {   static UINT64 q[7];                                   /* §shadow-pt */
        const UINT64 w[7] = { g_pk_parks, g_pk_hits, g_pk_miss, g_pk_evict, g_pk_unkeyed, g_pk_ptkill, g_pk_drops };
        serial_printf("[jit] Δ §shadow-pt: 보관 %lu · 다시 붙임 %lu · 새 칸 %lu · 쫓아냄 %lu · 열쇠 없어 하나씩 뗌 %lu · 보관 칸 PTE 쓰기 %lu · 버림 %lu · 지금 보관 %u\n",
                      w[0] - q[0], w[1] - q[1], w[2] - q[2], w[3] - q[3], w[4] - q[4], w[5] - q[5], w[6] - q[6], (UINT64)g_pk_used);
        for (unsigned i = 0; i < 7u; i++) q[i] = w[i]; }
    {   extern UINT64 g_win_sites, g_win_tlbtail[4];
        static UINT64 q[5];
        serial_printf("[jit] Δ §win-pg 번역: 창 자리 %lu · TLB 꼬리 (뒤집지 않음 %lu · 뒤집었는데 창 아님 %lu · A 판 %lu)\n",
                      g_win_sites - q[4], g_win_tlbtail[0] - q[0], g_win_tlbtail[1] - q[1], g_win_tlbtail[3] - q[3]);
        for (unsigned i = 0; i < 4u; i++) q[i] = g_win_tlbtail[i];
        q[4] = g_win_sites; }
    {   static UINT64 w[3 + WO_N + 2];
        const UINT64 c[3 + WO_N + 2] = { g_wf_kind[0], g_wf_kind[1], g_wf_kind[2], g_wf_ours[WO_DEV], g_wf_ours[WO_CODE], g_wf_ours[WO_FRAME],
                                         g_wf_ours[WO_LARGE], g_wf_ours[WO_BACK], g_wf_guest[0], g_wf_guest[1] };
        serial_printf("[jit] Δ 창 폴트 종류: 채움 %lu · 게스트 의미 %lu (세그 게이트 %lu · 페이지 권한 %lu) · 우리 구현 %lu → 고침 (장치 %lu · 코드 쓰기 %lu · 프레임 %lu · 큰 페이지 %lu · 백킹 %lu)\n",
                      c[0] - w[0], c[1] - w[1], c[8] - w[8], c[9] - w[9], c[2] - w[2], c[3] - w[3], c[4] - w[4], c[5] - w[5], c[6] - w[6], c[7] - w[7]);
        for (unsigned i = 0; i < 3u + WO_N + 2u; i++) w[i] = c[i]; }
}
void win_report(void)
{
    extern UINT64 g_win_sites, g_win_rej[4], g_win_tlbtail[4];
    if (!g_win_on) return;
    {   extern UINT64 g_stub_sites[4], g_stub_skip[8], g_stub_faults[4], g_stub_badsite;   /* §stub2 */
        if (g_stub_sites[0] | g_stub_sites[1] | g_stub_sites[2])
            serial_printf("[jit] §stub2: 자리 RD %lu WR %lu RF %lu RB %lu · 안 탄 것 (창 밖 %lu · 비평탄 %lu · 폭 %lu · k %lu · wfa %lu · 재료 %lu) · 폴트 RD %lu WR %lu RF %lu RB %lu · 자리 못 찾음 %lu\n",
                          g_stub_sites[0], g_stub_sites[1], g_stub_sites[2], g_stub_sites[3], g_stub_skip[0], g_stub_skip[1], g_stub_skip[2],
                          g_stub_skip[3], g_stub_skip[4], g_stub_skip[5], g_stub_faults[0], g_stub_faults[1], g_stub_faults[2], g_stub_faults[3], g_stub_badsite); }
    serial_printf("[jit] §win-pg: 창 번역 안의 TLB 꼬리 — 뒤집지 않음 %lu · 뒤집었는데 창 아님 %lu · A 판 %lu (창 자리 %lu)\n",
                  g_win_tlbtail[0], g_win_tlbtail[1], g_win_tlbtail[3], g_win_sites);
    serial_printf("[jit] §win-frag: 창 자리 %lu · 손 조각 · x87 창 %lu (누적, 번역 시간)\n",
                  g_win_sites, g_win_rej[3]);
    {   extern UINT64 g_mat_hole_n[6];
        serial_printf("[jit] §mat-hole: 재료 — 읽기 창 %lu · 비-창 %lu · 쓰기 창 %lu · 비-창 %lu · x87 창 %lu · 비-창 %lu (누적, 번역 시간)\n",
                      g_mat_hole_n[0], g_mat_hole_n[1], g_mat_hole_n[2], g_mat_hole_n[3], g_mat_hole_n[4], g_mat_hole_n[5]); }
    serial_printf("[jit] §win0 항등: 붙임 %lu · 뗌 %lu · 전체 리셋 %lu · 붙임 실패 %lu · 지금 붙은 %u | VM 안 폴트 %lu (다시 %lu · 착지 %lu · ★자리 밖 %lu) · 자리 고침 %lu (모양 아님 %lu)\n",
                  g_win_maps, g_win_unmaps, g_win_resets, g_win_map_fail, (UINT64)g_win_nmapped,
                  g_winvm_faults, g_winvm_retry, g_winvm_land, g_winvm_badsite, g_winvm_patched, g_winvm_patch_bad);
    {   extern UINT64 g_winvm_site_own, g_winvm_site_dk[4], g_winvm_site_fail; extern UINT32 g_winvm_site_maxlen;
        serial_printf("[jit] §win-site: 자리 전용 판정 %lu (장치 자리 안 완결 %lu · 옛 장치 갈래: 저장 %lu · 읽기 %lu · RMW %lu) · 못 지음 %lu · 최대 %u B\n",
                      g_winvm_site_own, g_winvm_site_dk[3], g_winvm_site_dk[0], g_winvm_site_dk[1], g_winvm_site_dk[2], g_winvm_site_fail, (UINT64)g_winvm_site_maxlen); }
    if (g_win_pg_on)
        serial_printf("[jit] §win-pg: 붙임 %lu · 뗌 %lu · 통째 비우기 %lu · 프레임 훑기 %lu · 목록 넘침 %lu · 붙임 실패 %lu · 지금 붙은 %u\n",
                      g_pgw_maps, g_pgw_unmaps, g_pgw_resets, g_pgw_frame_scans, g_pgw_overflow, g_pgw_map_fail, (UINT64)g_pgw_n);
}
/* ★§win0 — 비우기 둘.  `tlb_flush_xlate` = «변환만 바뀌었다» (INVLPG · CR0.PG/WP · CR3 · CR4 · pte_gen 랩 · HV 왕복):
 *   소프트 TLB 만.  창은 PG=0 블록의 항등 사상(선형 = 물리)이라 변환 사건과 무관하다.  `tlb_flush_all` = 기본 —
 *   백킹·별칭이 바뀌었을 수도 있다 (A20 · 스냅샷 · 영역 해제 · SMRAM · 상태 재적재): 창도 비운다.  새 자리가 기본을
 *   부르면 느릴 뿐 틀리지 않는다 — 그래서 «덜 비우는 쪽» 을 이름 붙여 골라 쓴다. */
void tlb_flush_xlate(void);
void tlb_flush_all(void)
{
    win_flush_all();
    tlb_flush_xlate();
}
static INT8 g_ptw_on;
static UINT32 g_ptw_nf;
static void ptw_reset(void);
/* 지금 벌 하나를 통째로 (주 · 희생자) — 맥락 칸을 새 CR3 에 내줄 때 (`tlb_cr3_switch` 미스) · 아래 «모든 벌» 의 몸 */
static void tlb_set_kill(void)
{
    tlb_xgen_bump();
    for (UINT32 i = 0; i < TLB_N; i++) tlb_ent_kill(&g_tlb[i]);
    tlb_victim_kill_all();                                     /* §tlb-victim — 수명은 주 TLB 와 같다 */
}
/* 소프트 TLB 를 통째로 — 모든 벌 (`tlb_flush_xlate`) */
static UINT32 *g_ptw_wgen, g_ptw_epoch;
static void tlb_soft_kill_all(void)
{
    if (g_pte_framebits) memset(g_pte_framebits, 0, ((g_dc_maxline >> 5) + 7u) / 8u);   /* §pte-watch — 항목이 전부 죽는다: 금지를 푼다 */
    TLB_SETS_EACH(tlb_set_kill());
    for (unsigned c = 0; c < PGW_NCTX; c++) g_tlb_sets[c].used = (UINT8)(&g_tlb_sets[c] == g_ts);
    if (g_ptw_wgen && ++g_ptw_epoch == 0u) { memset(g_ptw_wgen, 0, (size_t)g_ptw_nf * sizeof *g_ptw_wgen); g_ptw_epoch = 1u; }   /* §ptw */
}
void coh_clear_all(void);
void tlb_flush_xlate(void)
{
    coh_clear_all();                                           /* §coh */
    if (g_ptw_on > 0) ptw_reset();                            /* §ptw — 감시 전부 푼다: 항목·창이 전부 죽는다 */
    win_pg_flush_all();                                        /* §win-pg — 창(맥락 전부)은 TLB 다: 변환 사건에 같이 죽는다 */
    g_tlb_flush_gen++; g_tlb_flush_n_all++;
    tlb_soft_kill_all();
}
/* §fast — 「이 gpa 프레임의 백킹/perm 이 바뀌었다」: 그 프레임을 든 항목만 비운다.  전체 flush 는
 * 뱅크 전환(`vbe_remap_window_to_bank`: 16 페이지, 게임은 초당 수천 번)에서 재채움 폭풍이 된다.
 * 1 단(lin→gpa)은 안 건드린다 — 그건 CR3/INVLPG 의 몫. */
void tlb_flush_gpa(UINT32 gpa)
{
    UINT32 frame = gpa & ~0xFFFu;
    g_tlb_flush_n_gpa++;
    win_flush_frames(frame, (UINT64)frame + 0x1000u);         /* §win0 */
    win_pg_flush_frames(frame, (UINT64)frame + 0x1000u);      /* §win-pg */
    TLB_SETS_EACH(TLB_FRAME_EACH(frame, i, tlb_ent_kill(&g_tlb[i])); tlb_victim_kill_frame(frame, frame + 0x1000u));   /* §tlb-frame — 역표 (죽은/대형은 사슬에 없다) · §tlb-ctx 모든 벌 */
}
/* 범위 판: [base, base+size) 의 프레임을 든 항목만.  MMIO 창 등록/해제(VGA 는 레지스터 쓰기마다 창을
 * 떼었다 다시 단다)에서 전체 flush 는 재채움 폭풍 — 실측 2026-09-18 SR 여러 파트 버벅. */
void tlb_flush_gpa_range(UINT64 base, UINT64 size)
{
    UINT64 lo = base & ~0xFFFull, hi = (base + size + 0xFFFull) & ~0xFFFull;
    if (size == 0) return;
    g_tlb_flush_n_range++;
    win_flush_frames(lo, hi);                                  /* §win0 */
    win_pg_flush_frames(lo, hi);                               /* §win-pg */
    TLB_SETS_EACH(                                             /* §tlb-ctx — 모든 벌 */
        for (UINT32 i = 0; i < TLB_N; i++)
            if (g_tlb_frame[i] != TLB_FRAME_NONE && (UINT64)g_tlb_frame[i] >= lo && (UINT64)g_tlb_frame[i] < hi)
                tlb_ent_kill(&g_tlb[i]);
        tlb_victim_kill_frame((UINT32)lo, (UINT32)(hi > 0xFFFFFFFFull ? 0xFFFFFFFFull : hi)));
}
tlb_ent_t *tlb_lookup(UINT32 lin)
{
    /* JIT_NOTLB=1 — bypass the software TLB entirely (walk every access).  A
     * V86 monitor that remaps its EMS page frame changes PTEs under the guest;
     * if any of those remaps escape our invalidation the cached translation goes
     * stale and the guest reads the wrong page.  This switch isolates that. */
    static int notlb = -1;
    if (notlb < 0) { const char *e = getenv("JIT_NOTLB"); notlb = (e && *e && *e != '0') ? 1 : 0; }
    if (notlb) return NULL;
    tlb_ent_t *t = &g_tlb[TLB_IDX(lin >> 12)];
    UINT32 pg = lin >> 12;
    if (t->valid && t->tag == pg) return t;
    /* §tlb-victim — 페이지 워크 «전» 에 희생자에서 찾는다.  있으면 주 칸과 맞바꾼다 (주 칸의 것이 살아 있으면 그 자리로). */
    for (UINT32 i = 0; i < TLB_VICTIM_N; i++) {
        tlb_ent_t *v = &g_tlb_victim[i];
        if (!v->valid || v->tag != pg) continue;
        tlb_ent_t tmp = *t;
        *t = *v;
        if (tmp.valid && !tmp.large) *v = tmp; else v->valid = 0;
        tlb_frame_set((UINT32)(t - g_tlb), t->frame);          /* §pse-split — 큰 페이지 조각도 4 KB 프레임을 든다 */
        tlb_pdi_set((UINT32)(t - g_tlb), t->tag >> 10);       /* §tlb-pdi — 칸의 페이지가 바뀌었다 */
        g_tlb_victim_hits++;
        return t;
    }
    return NULL;
}

/* §fast — 직접 호스트 포인터 빠른 길의 «자격».
 *
 * ★★규칙은 하나다: **소프트 EPT 를 비춘다** (2026-09-17, 사용자 지적 「gpa 는 토글되지 않는다」).
 *   `guest_pages[pg]`(gpa → 호스트 백킹)와 `guest_pages_perm[pg]`(R/W/X)가 2 단 매핑의 정본이고
 *   (`vm_remap_page`·`vm_set_page_perm` 이 갱신한다 — HV 축의 EPT 슬롯과 같은 자리), 읽기는
 *   R 이면, 쓰기는 W 이면 그 포인터로 곧장 간다.  MMIO 등록 여부는 «보지 않는다» — HV 에서도
 *   EPT 매핑이 있는 페이지의 핸들러는 안 돈다 (`mmio.c` region_for 의 「perm 그림자가 정본」).
 * ★옛 규칙(A0000~FFFFF 통째 제외 + `mmio_is_mmio`)은 «백킹이 바뀌는 자리에 flush 훅이 없어서»
 *   창을 통째로 피한 것이었다 — 그리고 창 밖(S3 새 MMIO 창·LFB 애퍼처 = BAR 값)은 못 덮는 불완전한
 *   불변식이었다.  이제 백킹/권한이 바뀌는 자리(`vm_remap_page`·`vm_set_page_perm`·`vm_map_region`·
 *   `mmio_register/unregister`)가 `tlb_flush_all()` 을 부른다 — 그것이 불변식이다.
 * ★실측(DESIGN-CHAIN §7-b 레버 2): DOS idle 읽기의 45 % 가 물리 E9000(SeaBIOS 의 ROM 안 변수)으로
 *   가는 느린 길이었다 — PAM 섀도/ROM 읽기가 fast 가 못 돼서.
 * ★A20: fast 경로는 hostpg 로 곧장 읽으므로 게이트를 **여기서** 건다.  게이트가 바뀌면 TLB 를
 *   비우므로 항목이 자기 마스크보다 오래 살 수 없다. */
UINT8 *mem_fast_hostptr(UINT32 gpa, BOOLEAN is_write)
{
    UINT32 frame = (gpa & ~0xFFFu) & g_a20_mask;
    UINT32 pg    = frame >> GUEST_PAGE_SHIFT;
    UINT8  need  = is_write ? GUEST_PERM_W : GUEST_PERM_R;
    if (pg >= g_guest_num_pages) {
        /* ★RAM 위 (2026-09-18) — LFB 류 BAR 슬롯.  소프트 EPT 의 그 절반은 `guest_himaps[]`(≤16 칸,
         *   `vbe_lfb_jit_set` 이 슬롯과 함께 perm 을 갱신한다).  ★단 MMIO 가 청구한 페이지는 안 준다:
         *   LFB 트랩(`cl_memsys_trap`)은 슬롯만 내리고 MMIO 를 등록할 뿐 himap perm 을 안 바꾸므로, C 경로
         *   (`region_for` 가 MMIO 를 먼저 본다)와 같은 순서여야 한다.  등록/해제가 TLB 를 비우니 낡지 않는다.
         *   채움 때만 도는 검사다. */
        if (mmio_is_mmio(frame, is_write)) return NULL;
        for (UINTN i = 0; i < guest_himap_count; i++) {
            const guest_himap_t *m = &guest_himaps[i];
            if (frame >= m->gpa && frame + 0x1000u <= m->gpa + m->size) {
                if (!(m->perm & need)) return NULL;
                return (UINT8 *)(UINTN)(m->host + (frame - m->gpa)) + (gpa & 0xFFFu);
            }
        }
        return NULL;
    }
    if (!guest_pages[pg]) return NULL;
    if (!guest_pages_perm) return NULL;
    if (!(guest_pages_perm[pg] & need)) return NULL;
    if (mmio_over_direct_frame(frame)) return NULL;   /* §win-pace — 직접 사상이어도 페이서 판 VGA 창은 장치로 (버스 시간) */
    return guest_pages[pg] + (gpa & 0xFFFu);
}

/* `fast` 는 두 비트다: TLB_FAST_R(읽기) · TLB_FAST_W(쓰기).  W 는 R 이 있을 때만 선다 (RMW 가
 * 비트 하나로 둘을 묻는다). */
/* §tlb-tags — 파생 태그를 다시 센다.  CR0.WP 는 채움 시점 값(`g_tlb_wp`)이다 — WP 가 바뀌면 `cr_store` 가
 * TLB 를 통째로 비우므로 낡은 값으로 산 항목이 없다. */
void tlb_set_wp(BOOLEAN wp) { g_tlb_wp = wp ? 1u : 0u; }
static inline BOOLEAN tlb_set_is_cur(void) { return g_ts == &g_tlb_sets[g_pgw_cur]; }   /* §tlb-ctx — «모든 벌» 사건 안이면 거짓 */
static inline void tlb_tags_refresh(tlb_ent_t *t)
{
    UINT32  pg   = t->tag << 12;
    /* ★§pse-split — 4 MB 페이지 조각 (`large`) 도 일반 RAM 이면 빠른 길을 탄다 (프레임 = 그 4 KB 조각).  장치 프레임 · 코드 페이지
     *   쓰기 · 창 사상은 아직 큰 페이지를 뺀다 (1 단계 — 그 셋은 PTE 감시·창 무효화가 PTE 를 전제한다). */
    BOOLEAN r_ok = t->valid && (t->fast & TLB_FAST_R) && t->accessed;
    BOOLEAN w_ok = t->valid && (t->fast & TLB_FAST_W) && t->accessed && t->dirty;
    /* ★§mmio-first — 장치 프레임(호스트 포인터 없음 · 영역 있음)이면 같은 판정으로 «페이지 | TLB_TAG_DEV» 를 넣는다.
     *   빠른 비교의 P 는 하위 12 비트가 0 이라 이 값과 절대 안 맞는다(빠른 길은 그대로 미스) — 느린 착지의 첫 줄이
     *   `P | TLB_TAG_DEV` 로 다시 비교해 맞으면 장치 전용 길로 간다 (권한·A/D·걸침이 여기 접혀 있다). */
    if (!t->hostpg && t->region) {
        pg |= TLB_TAG_DEV;
        r_ok = t->valid && !t->large && t->accessed;           /* §pse-split — 장치 조각은 아직 C (PTE 감시가 없다) */
        w_ok = r_ok && t->dirty;
    }
    /* ★§smc-guard 3b — 코드 페이지 (호스트 포인터 있음 · 영역 있음): 읽기는 RAM 빠른 길, 쓰기만 장치 착지 («P | DEV»).
     *   `fast` 에 W 가 없으니 C·DSL 의 W 비트 검사는 느린 길로 간다 — 그쪽은 `dc_note_write` 가 핸들러를 부른다. */
    if (t->hostpg && t->region) {
        BOOLEAN wd = t->valid && !t->large && t->accessed && t->dirty;
        t->tag_rs = r_ok ? pg : TLB_TAG_NONE;
        t->tag_ru = (r_ok && t->us) ? pg : TLB_TAG_NONE;
        t->tag_ws = (wd && (t->rw || !g_tlb_wp)) ? (pg | TLB_TAG_DEV) : TLB_TAG_NONE;
        t->tag_wu = (wd && t->us && t->rw) ? (pg | TLB_TAG_DEV) : TLB_TAG_NONE;
        if (g_win_pg_on && t->valid && (t->large ? g_win_lg_on : t->pte_a != 0) && tlb_set_is_cur()) win_pg_note(t);   /* §win-pg — 읽기만 붙는다 (쓰기 태그는 DEV) · §win-large */
        return;
    }
    t->tag_rs = r_ok ? pg : TLB_TAG_NONE;
    t->tag_ru = (r_ok && t->us) ? pg : TLB_TAG_NONE;
    t->tag_ws = (w_ok && (t->rw || !g_tlb_wp)) ? pg : TLB_TAG_NONE;
    t->tag_wu = (w_ok && t->us && t->rw) ? pg : TLB_TAG_NONE;
    if (g_win_pg_on && t->valid && (t->large ? g_win_lg_on : t->pte_a != 0) && tlb_set_is_cur()) win_pg_note(t);   /* §win-large — 큰 조각도 */   /* §win-pg — 창 사상도 이 태그로 · §tlb-ctx 지금 맥락의 벌만 (남의 벌 항목은 지금 창에 붙이면 안 된다 — 그 창은 `win_pg_ro_frame` 이 맞춘다) */
}
static inline void tlb_ent_kill(tlb_ent_t *t)
{ t->valid = 0; t->tag_rs = t->tag_ru = t->tag_ws = t->tag_wu = TLB_TAG_NONE; tlb_frame_set((UINT32)(t - g_tlb), TLB_FRAME_NONE);
  tlb_pdi_set((UINT32)(t - g_tlb), TLB_PDI_NONE); }
/* 채움 자리의 짝 — 모든 항목이 그림자에 든다.  ★§pse-split (2026-11-29) — 4 MB 페이지 항목도 이제 그 4 KB 조각의 프레임을
 *   들므로 (`tlb_fill_large`) 역표에 넣는다: SMC 보호·§pte-watch·§ptw 가 프레임으로 W 를 거두는 자리가 조각도 찾아야 한다. */
static inline void tlb_frame_note(tlb_ent_t *t)
{ tlb_frame_set((UINT32)(t - g_tlb), t->frame); tlb_pdi_set((UINT32)(t - g_tlb), t->tag >> 10); }
/* ★★§ptw — PT 프레임 감시 (DESIGN-JIT-RING0 §3.1 · B4 1 단계).
 *   걷기가 본 PD(CR3 프레임)·PT 프레임을 감시한다: 그 프레임은 쓰기 빠른 길을 잃고(`tlb_set_fast` · 이미 든 항목·창 페이지는
 *   W 만 뺀다 — 변환은 그대로), C 쓰기 알림(`dc_note_write`)이 쓴 PDE/PTE 를 «대기» 에 적는다.  같은 값 MOV CR3 는 대기만
 *   무효화한다 (`tlb_cr3_reload`) — 통째 비우기가 없다.
 *   ★쓰기 때 죽이지 않는다 — RAM 변환은 비우기 사건까지 낡은 채 산다 (§TLB · SR/JemmEx 의 자기중첩 페이지 표 스택이 거기에
 *   기댄다).  실기도 그렇다: CR3 재적재 뒤에 바뀐 PTE 만 새로 걷는 것과 전부 버리는 것은 게스트에게 구별되지 않는다.
 *   수명 = 비우기 세대 — `tlb_flush_xlate` 가 집합·대기를 지운다.  못 믿게 되면(`ptw_untrust`: 집합 넘침 · 두 PDE 가 한 PT ·
 *   RAM 밖 프레임 · 세대 안의 다른 CR3 · VM 왕복의 네이티브 쓰기) 다음 같은 값 CR3 는 예전처럼 통째로 비운다. */
#define PTW_MAX      4096u                     /* 맥락마다 감시 프레임 상한 */
#define PTW_PEND     256u                      /* 대기 선형 페이지 상한 — 넘으면 그 PDE 의 4 MB 통째로 */
#define PTW_R_PD     0x8000u
#define PTW_R_PT     0x4000u
#define PTW_R_MULTI  0x2000u                   /* 한 PT 를 서로 다른 PDE 자리가 가리킨다 — 역사상이 하나가 아니다 (PAE: 한 PD 를 다른 PDPTE 자리가) */
#define PTW_R_PDPT   0x10000u                  /* §ptw-pae — PDPT (32 B) 를 담은 프레임 */
#define PTW_R_IDX    0x07FFu                   /* PT 의 PDE 단위 번호 (2 단 = lin>>22 · PAE = lin>>21) */
#define PTW_R_SLOT   0x1800u                   /* §ptw-pae — PD 의 PDPTE 자리 (lin>>30) << 11 · 2 단은 0 */
#define PTW_NUNIT    2048u                     /* PDE 단위 수 상한 (PAE 2048 · 2 단 1024) */
enum { PTWF_OVER, PTWF_MULTI, PTWF_OUTSIDE, PTWF_CR3, PTWF_VM, PTWF_PDPT, PTWF_N };
UINT8  *g_ptw_bits;                            /* 1 bit / RAM 프레임: 어느 맥락이든 감시 중 (command.h `dc_note_write` 가 본다) */
UINT8   g_ptw_self;                            /* 우리 걷기의 A/D 되쓰기 — 변환을 안 바꾼다: 대기에 안 적는다 */
static INT8    g_ptw_on = -1;                 /* 앞(tlb_flush_xlate)에 임시 선언이 있다 */
static BOOLEAN g_ptw_full;                     /* 못 믿는다 — 다음 CR3 쓰기는 통째로 */
static UINT32 *g_ptw_role;                     /* 프레임별: PDPT · PD | 자리 · PT | 단위 · MULTI (맥락이 같이 쓴다 — 같은 pdi 면 공유 PT 가 된다) */
static UINT8  *g_ptw_cmask;                    /* 프레임별: 감시하는 맥락 (§win-ctx 맥락 번호의 비트) */
static UINT32 *g_ptw_wgen, g_ptw_epoch = 1;    /* 프레임별: 쓰기 빠른 길을 «준» 소프트 TLB 세대 — 이 세대에 준 적 없으면 뺄 것도 없다 (앞에 임시 선언) */
static UINT32  g_ptw_nf, g_ptw_list[PGW_NCTX][PTW_MAX], g_ptw_n[PGW_NCTX], g_ptw_cr3 = ~0u;
static UINT32  g_ptw_pend[PTW_PEND], g_ptw_npend;           /* 대기 — 지금 맥락만 */
static UINT8   g_ptw_pend_pdi[PTW_NUNIT / 8u], g_ptw_live_pdi[PGW_NCTX][PTW_NUNIT / 8u];   /* 1 bit / PDE 단위: 대기 · 그 맥락에 채운 적 있다 */
/* ★§pde-same — 그 맥락의 걷기가 «마지막으로 본» PDE 값 (A 를 세운 뒤의 값).  산 칸 (`g_ptw_live_pdi`) 일 때만 뜻이 있다.
 *   PD 쓰기 뒤 그 칸의 값이 이것과 같으면 대기에 안 든다 — 그 칸으로 만든 변환은 전부 이 값 (또는 이미 대기에 든 옛 값) 에서 왔다:
 *   값을 바꾼 쓰기는 늘 대기를 남기고, 대기는 비우기 사건까지 안 지워지므로 «같은 값으로 돌아오는 쓰기» 를 건너뛰어도 낡은 변환이 안 남는다. */
static UINT32  g_ptw_pde_seen[PGW_NCTX][PTW_NUNIT];   /* PAE 는 하위 4 B (상위는 걷기가 0 으로 거른다) */
static UINT8   g_ptw_pend_bulk[PTW_NUNIT / 8u];                   /* §shadow-pt — PDE 대기 중 «PTE 쓰기가 많아» 뭉뚱그린 것 (그 PT 는 보관하면 안 된다) */
UINT64 g_ptw_pde_same;
static BOOLEAN g_ptw_pend_pdi_any;                              /* 대기 PDE 비트가 하나라도 섰다 — 빈 대기를 훑지 않는다 (같은 값 CR3 마다 128 B) */
UINT64 g_ptw_reload_part, g_ptw_reload_full, g_ptw_writes, g_ptw_kill_pg, g_ptw_kill_pdi, g_ptw_marks, g_ptw_why[PTWF_N];
UINT64 g_ptw_sw, g_ptw_sw_full, g_ptw_kill_other;
/* ★§coh (12-13 · 조사용 · `JIT_COH=1` · `JIT_RING0=0` 과 함께) — «페이지 걷기 일관성에 기대는» 게스트 자리 사냥 (Win98 그림판 HV 오류).
 *   Win9x 는 유효한 PTE 를 다른 프레임으로 바꾼 뒤 INVLPG · CR3 없이 곧바로 그 페이지를 쓴다 (VMM FlushMappedCacheBlock ·
 *   Henry Wong 2015 «pagewalk coherence» — patcher9x 가 그 한 자리만 고친다).  걷기가 일관되지 않은 CPU (AMD Bulldozer · Zen) 는
 *   그 사이 옛 변환 (투기적으로 미리 걸은 것 포함) 을 쓸 수 있다.  §stale-tlb 는 소프트 TLB 에 «이미 든» 항목만 봐서 그 자리를 못 잡았다.
 *   여기는 TLB 적중과 상관없이: 감시 PT 의 PTE 가 «있음 → 다른 프레임 · 없음» 으로 바뀐 선형 페이지를 «위험» 에 적고 (그 항목은 죽여
 *   다음 접근이 xlate 로 오게), 무효화 (INVLPG 그 페이지 · CR3 쓰기 · 통째 비우기) 전에 그 페이지를 쓰면 (쓴 곳 · 쓰는 곳) 을 찍는다.
 *   옛 값은 PT 프레임 그림자 (감시를 시작할 때 복사 · 쓰기마다 갱신) 에서.  2 단 페이징만 · 감시를 못 믿는 동안은 못 본다. */
static int g_coh = -1;
static UINT32 **g_coh_sh;                                  /* PT 프레임별 그림자 (4 KB) */
typedef struct { UINT32 lpg, oldv, newv, wip; UINT16 wcs; } coh_ent_t;
static coh_ent_t g_coh_ent[1024];
UINT32 g_coh_n;
static UINT64 g_coh_marks, g_coh_hits, g_coh_flush;
static void ptw_kill_lpg(UINT32 lpg);
static inline BOOLEAN coh_on(void)
{
    if (__builtin_expect(g_coh < 0, 0)) {
        const char *e = getenv("JIT_COH"); g_coh = (e && *e == '1');
        if (g_coh) serial_printf("[jit] §coh: 켬 — PTE (있음 → 다른 프레임 · 없음) 뒤 무효화 전 사용을 찍는다\n");
    }
    return g_coh > 0;
}
static void coh_shadow_sync(UINT32 f)
{
    if (!g_coh_sh) g_coh_sh = (UINT32 **)calloc(g_ptw_nf, sizeof *g_coh_sh);
    if (!g_coh_sh || f >= g_ptw_nf) return;
    if (!g_coh_sh[f]) g_coh_sh[f] = (UINT32 *)malloc(4096);
    if (!g_coh_sh[f]) return;
    for (UINT32 i = 0; i < 1024u; i++) g_coh_sh[f][i] = mem_read32((f << 12) + i * 4u);
}
void coh_clear_all(void) { if (g_coh_n) { g_coh_n = 0; g_coh_flush++; } }
static void coh_clear_lpg(UINT32 lpg) { for (UINT32 j = 0; j < g_coh_n; ) { if (g_coh_ent[j].lpg == lpg) g_coh_ent[j] = g_coh_ent[--g_coh_n]; else j++; } }
static void coh_note(UINT32 f, UINT32 pdi, UINT32 i0, UINT32 i1)
{
    if (!g_coh_sh || f >= g_ptw_nf || !g_coh_sh[f] || g_mmu_pae) return;
    {   /* 지금 PD 의 그 칸이 정말 이 프레임을 가리킬 때만 — 풀려 데이터로 다시 쓰인 옛 PT 프레임 (감시는 비우기까지 남는다) 은 빼고 그림자만 맞춘다 */
        const jit_cpu_t *c = g_jit_active_c;
        const UINT32 pde = c ? mem_read32(((UINT32)c->cr3 & 0xFFFFF000u) + pdi * 4u) : 0u;
        if (!(pde & 1u) || (pde & 0x80u) || (pde & 0xFFFFF000u) != (f << 12)) {
            for (UINT32 i = i0; i <= i1 && i < 1024u; i++) g_coh_sh[f][i] = mem_read32((f << 12) + i * 4u);
            return;
        }
    }
    for (UINT32 i = i0; i <= i1 && i < 1024u; i++) {
        const UINT32 o = g_coh_sh[f][i], n = mem_read32((f << 12) + i * 4u);
        g_coh_sh[f][i] = n;
        if (!(o & 1u) || ((n & 1u) && !((o ^ n) & 0xFFFFF000u))) continue;   /* 없던 것 · 같은 프레임 (권한·A/D 만) = 안전 */
        const UINT32 lpg = ptw_unit_lpg(pdi, i);
        coh_clear_lpg(lpg);
        if (g_coh_n < 1024u) {
            const jit_cpu_t *c = g_jit_active_c;
            g_coh_ent[g_coh_n++] = (coh_ent_t){ lpg, o, n, c ? (UINT32)c->rip : 0u, c ? c->seg[VM_SEG_CS].selector : 0u };
        }
        g_coh_marks++;
        ptw_kill_lpg(lpg);
    }
}
/* PDE (지금 CR3 의 PD) 가 «있음 → 다른 PT/없음» 으로 바뀌면 그 4 MB 를 위험에 (lpg 칸에 0x80000000 | pdi) */
static void coh_note_pd(UINT32 f, UINT32 i0, UINT32 i1)
{
    const jit_cpu_t *c = g_jit_active_c;
    if (!g_coh_sh || f >= g_ptw_nf || !g_coh_sh[f] || g_mmu_pae || !c) return;
    const BOOLEAN cur = ((UINT32)c->cr3 >> 12) == f;
    for (UINT32 i = i0; i <= i1 && i < 1024u; i++) {
        const UINT32 o = g_coh_sh[f][i], n = mem_read32((f << 12) + i * 4u);
        g_coh_sh[f][i] = n;
        if (!cur || !(o & 1u) || ((n & 1u) && !((o ^ n) & 0xFFFFF080u))) continue;
        for (UINT32 j = 0; j < g_coh_n; ) { if (g_coh_ent[j].lpg == (0x80000000u | i)) g_coh_ent[j] = g_coh_ent[--g_coh_n]; else j++; }
        if (g_coh_n < 1024u) g_coh_ent[g_coh_n++] = (coh_ent_t){ 0x80000000u | i, o, n, (UINT32)c->rip, c->seg[VM_SEG_CS].selector };
        g_coh_marks++;
        for (UINT32 k = 0; k < TLB_N; k++) if (g_tlb[k].valid && (g_tlb[k].tag >> 10) == i) tlb_ent_kill(&g_tlb[k]);
        for (UINT32 k = 0; k < TLB_VICTIM_N; k++) if (g_tlb_victim[k].valid && (g_tlb_victim[k].tag >> 10) == i) g_tlb_victim[k].valid = 0;
    }
}
static void coh_report(void) { serial_printf("[jit] §coh: 위험 표시 %lu · 무효화 전 사용 %lu · 비우기 %lu\n", g_coh_marks, g_coh_hits, g_coh_flush); }
void coh_use(const jit_cpu_t *c, UINT32 lin, unsigned kind)
{
    const UINT32 lpg = lin >> 12;
    for (UINT32 j = 0; j < g_coh_n; j++) {
        if (g_coh_ent[j].lpg != lpg && g_coh_ent[j].lpg != (0x80000000u | (lpg >> 10))) continue;
        const coh_ent_t *e = &g_coh_ent[j];
        static UINT64 seen[1024]; static UINT32 nseen;
        const UINT64 key = ((UINT64)e->wip << 32) ^ (UINT32)c->rip ^ ((UINT64)kind << 62);
        if (!g_coh_hits++) atexit(coh_report);
        for (UINT32 i = 0; i < nseen; i++) if (seen[i] == key) return;
        if (nseen < 1024u) seen[nseen++] = key;
        serial_printf("[jit] §coh #%lu 무효화 전 %a lin=%x · PTE %x → %x · 바꾼 곳 %x:%x · 쓰는 곳 %x:%x CPL%u · CR3 %x\n",
                      g_coh_hits, (UINT64)(UINTN)(kind == 0 ? "인출/시스템" : kind == 1 ? "읽기" : "쓰기"), (UINT64)lin,
                      (UINT64)e->oldv, (UINT64)e->newv, (UINT64)e->wcs, (UINT64)e->wip,
                      (UINT64)c->seg[VM_SEG_CS].selector, (UINT64)(UINT32)c->rip, (UINT64)c->cpl, (UINT64)(UINT32)c->cr3);
        return;
    }
}
static void ptw_report(void);
static void ptw_init(void)
{
    g_ptw_on = 0;
    if (!g_dc_maxline) return;
    g_ptw_nf    = g_dc_maxline >> 5;
    g_ptw_bits  = (UINT8 *)calloc((g_ptw_nf + 7u) / 8u, 1);
    g_ptw_role  = (UINT32 *)calloc(g_ptw_nf, sizeof *g_ptw_role);
    g_ptw_cmask = (UINT8 *)calloc(g_ptw_nf, 1);
    g_ptw_wgen  = (UINT32 *)calloc(g_ptw_nf, sizeof *g_ptw_wgen);
    if (!g_ptw_bits || !g_ptw_role || !g_ptw_cmask || !g_ptw_wgen) {
        free(g_ptw_bits); free(g_ptw_role); free(g_ptw_cmask); free(g_ptw_wgen);
        g_ptw_bits = NULL; g_ptw_role = NULL; g_ptw_cmask = NULL; g_ptw_wgen = NULL; return;
    }
    g_ptw_on = 1;
    (void)coh_on();                                            /* §coh — 노브 읽기 */
    {   const char *e = getenv("JIT_PTW_PAE"); g_ptw_pae_on = !(e && *e == '0'); }
    atexit(ptw_report);
    serial_printf("[jit] §ptw: 켬 — PT 프레임 감시 · 같은 값 CR3 는 대기만 · 값이 바뀌면 맥락 창 바꿔 끼우기\n");
}
/* §pae-jit — «PAE 페이징 중» (CR0.PG ∧ CR4.PAE).  CR4 · CR0.PG 가 바뀌면 `cr_store` 가 TLB 를 통째로 비우며 §ptw 감시도 푼다
 *   (`tlb_flush_xlate` → `ptw_reset`) — 감시 상태는 늘 한 모드의 것이다.
 * ★§ptw-pae (12-06) — §ptw · §shadow-pt 를 PAE 로 넓힌다.  «PDE 단위» 를 모드로 가른다:
 *     2 단  단위 = lin>>22 (1024 · 4 MB) · PT 1024 칸 × 4 B · 창의 2 MB 칸 둘 (h = 2u, 2u+1)
 *     PAE   단위 = lin>>21 (2048 · 2 MB) · PT  512 칸 × 8 B · 창의 2 MB 칸 하나 (h = u) — 게스트 PT 하나가 창 PT 한 장과 꼭 맞다
 *   맥락 열쇠 (CR3) = 2 단 프레임 · PAE 는 PDPT 주소 (CR3[31:5]) — Linux PAE 는 PDPT 32 B 를 슬랩에서 받아 한 프레임에 여럿이다.
 *   PD 는 PDPTE 자리 (lin>>30) 를 역할에 든다 (커널 PD 는 맥락이 함께 쓴다 — 자리가 같으면 공유).  PDPT 프레임도 감시한다:
 *   지켜보는 맥락의 PDPT 32 B 에 닿는 쓰기 → 못 믿음 (드물다 — 프로세스가 만들어질 때 · 실칩은 PDPTE 를 CR3 적재 때 캐시한다).
 *   같은 프레임의 남의 PDPT 쓰기 (fork) 는 거른다.  `JIT_PTW_PAE=0` = 예전처럼 PAE 동안 끔 (대조군). */
void mmu_note_mode(const jit_cpu_t *c) { g_mmu_pae = (UINT8)((c->cr4 & 0x20u) && (c->cr0 >> 31)); }
static inline BOOLEAN ptw_active(void)
{
    if (__builtin_expect(g_ptw_on < 0, 0)) ptw_init();
    return g_ptw_on > 0 && !g_ptw_full && (!g_mmu_pae || g_ptw_pae_on);
}
static inline BOOLEAN ptw_frame(UINT32 frame)
{
    UINT32 f = frame >> 12;
    return g_ptw_bits && f < g_ptw_nf && (g_ptw_bits[f >> 3] & (1u << (f & 7)));
}
/* §shadow-pt — 프레임이 맥락 c 의 감시에 들어 있나 · 지금 맥락의 PDE 대기 */
static BOOLEAN ptw_frame_ctx(UINT32 frame, unsigned c) { const UINT32 f = frame >> 12; return ptw_frame(frame) && (g_ptw_cmask[f] & (1u << c)); }
static BOOLEAN ptw_pdi_pending(UINT32 pdi) { return (g_ptw_pend_pdi[pdi >> 3] >> (pdi & 7)) & 1u; }
/* §shadow-pt — 칸 h 를 보관하기 전: 지금 맥락이면 그 칸의 대기 PTE 무효화를 창에서 먼저 치른다 (보관본이 낡지 않게 — 대기는 나중에
 *   «그 자리에 붙은» PT 를 짚는다).  PTE 쓰기를 뭉뚱그린 PDE 대기면 무엇이 낡았는지 몰라 보관하지 않는다 (FALSE). */
static void pgw_unmap(unsigned k, UINT32 lpg);
static BOOLEAN ptw_park_prep(unsigned k, UINT32 h)
{
    const UINT32 pdi = ptw_unit(h << 9);
    if (pgw_ctx_of(k) != g_pgw_cur) return TRUE;               /* 안 도는 맥락의 쓰기는 대기 없이 바로 뗐다 */
    if ((g_ptw_pend_bulk[pdi >> 3] >> (pdi & 7)) & 1u) return FALSE;
    for (UINT32 j = 0; j < g_ptw_npend; j++) if ((g_ptw_pend[j] >> 9) == h) pgw_unmap(k, g_ptw_pend[j]);
    return TRUE;
}
static void ptw_untrust(unsigned why)
{
    if (g_ptw_full || g_ptw_on <= 0) return;
    g_ptw_full = TRUE; g_ptw_why[why]++;
}
void ptw_untrust_vm(void)                       /* run.c — VM 왕복의 네이티브 쓰기는 알림을 안 지난다 */
{
    for (unsigned c = 0; c < PGW_NCTX; c++) if (g_ptw_n[c]) { ptw_untrust(PTWF_VM); return; }
}
/* 맥락 하나의 감시를 푼다 (그 맥락의 창을 버릴 때) — 다른 맥락이 안 쓰는 프레임은 감시에서 뺀다 */
static void ptw_ctx_drop(unsigned c)
{
    if (g_ptw_on <= 0) return;
    for (UINT32 i = 0; i < g_ptw_n[c]; i++) {
        const UINT32 f = g_ptw_list[c][i];
        g_ptw_cmask[f] &= (UINT8)~(1u << c);
        if (!g_ptw_cmask[f]) { g_ptw_bits[f >> 3] &= (UINT8)~(1u << (f & 7)); g_ptw_role[f] = 0; }
    }
    g_ptw_n[c] = 0;
    memset(g_ptw_live_pdi[c], 0, sizeof g_ptw_live_pdi[c]);
    if (c == g_pgw_cur) { g_ptw_npend = 0; memset(g_ptw_pend_pdi, 0, sizeof g_ptw_pend_pdi); memset(g_ptw_pend_bulk, 0, sizeof g_ptw_pend_bulk); g_ptw_pend_pdi_any = FALSE; }
    pk_free_ctx(c);                                           /* §shadow-pt — 그 맥락 감시가 풀렸다: 보관 PT 도 */
}
/* 통째 비우기 (`tlb_flush_xlate` — 소프트 TLB · 창 전부가 죽었다): 감시를 전부 푼다 */
static void ptw_reset(void)
{
    for (unsigned c = 0; c < PGW_NCTX; c++) ptw_ctx_drop(c);
    g_ptw_npend = 0; g_ptw_full = FALSE; g_ptw_cr3 = ~0u;
    memset(g_ptw_pend_pdi, 0, sizeof g_ptw_pend_pdi); memset(g_ptw_pend_bulk, 0, sizeof g_ptw_pend_bulk); g_ptw_pend_pdi_any = FALSE;
}
/* 새로 감시하는 프레임 — 그 프레임을 쓰기 가능으로 든 항목·창 페이지에서 W 만 뺀다 (변환은 그대로 산다). */
static void win_pg_ro_frame(UINT32 frame);
static void ptw_strip_w(UINT32 frame)
{
    if (g_ptw_wgen[frame >> 12] == g_ptw_epoch) {          /* 이 세대에 쓰기 빠른 길을 받은 항목이 있을 수 있다 */
        TLB_SETS_EACH(                                         /* §tlb-ctx — 모든 벌 (안 도는 벌의 항목도 그 프레임을 W 로 들 수 있다) */
            TLB_FRAME_EACH(frame, i, if (g_tlb[i].fast & TLB_FAST_W) { g_tlb[i].fast &= (UINT8)~TLB_FAST_W; tlb_tags_refresh(&g_tlb[i]); });
            for (UINT32 i = 0; i < TLB_VICTIM_N; i++) {
                tlb_ent_t *v = &g_tlb_victim[i];
                if (v->valid && !v->large && v->frame == frame && (v->fast & TLB_FAST_W)) { v->fast &= (UINT8)~TLB_FAST_W; tlb_tags_refresh(v); }
            });
    }
    win_pg_ro_frame(frame);                                    /* 창(모든 맥락)은 소프트 TLB 퇴출 뒤에도 남는다 — 프레임 비트가 거른다 */
}
static void ptw_mark_slow(UINT32 frame, UINT32 role)
{
    const UINT32 f = frame >> 12;
    const unsigned c = g_pgw_cur;
    if (f >= g_ptw_nf) { ptw_untrust(PTWF_OUTSIDE); return; }
    if (g_ptw_cmask[f]) {                                      /* 이미 감시 중 — 역할을 합친다 */
        UINT32 r = g_ptw_role[f];
        if (role & PTW_R_PDPT) r |= PTW_R_PDPT;
        if (role & PTW_R_PD) {
            if (!(r & PTW_R_PD)) r |= role & (PTW_R_PD | PTW_R_SLOT);
            else if ((r ^ role) & PTW_R_SLOT) r |= PTW_R_MULTI;
        }
        if (role & PTW_R_PT) {
            if (!(r & PTW_R_PT)) r |= role & (PTW_R_PT | PTW_R_IDX);
            else if ((r ^ role) & PTW_R_IDX) r |= PTW_R_MULTI;
        }
        g_ptw_role[f] = r;
        if (g_ptw_cmask[f] & (1u << c)) return;
    } else g_ptw_role[f] = role;
    if (g_ptw_n[c] == PTW_MAX) { ptw_untrust(PTWF_OVER); return; }
    g_ptw_list[c][g_ptw_n[c]++] = f;
    if (!g_ptw_cmask[f]) {
        g_ptw_cmask[f] = (UINT8)(1u << c);
        g_ptw_bits[f >> 3] |= (UINT8)(1u << (f & 7));
        g_ptw_marks++;
        if (g_coh > 0 && (role & (PTW_R_PT | PTW_R_PD))) coh_shadow_sync(f);   /* §coh */
        ptw_strip_w(frame);
    } else g_ptw_cmask[f] |= (UINT8)(1u << c);
}
static inline void ptw_mark(UINT32 frame, UINT32 role)
{
    const UINT32 f = frame >> 12;
    if (f < g_ptw_nf && (g_ptw_cmask[f] & (1u << g_pgw_cur))) {
        const UINT32 r = g_ptw_role[f];
        if ((role & PTW_R_PDPT) ? (r & PTW_R_PDPT)
            : (role & PTW_R_PD) ? ((r & PTW_R_PD) && ((r ^ role) & PTW_R_SLOT) == 0)
            : ((r & PTW_R_PT) && ((r ^ role) & PTW_R_IDX) == 0)) return;
    }
    ptw_mark_slow(frame, role);
}
/* 걷기 — PDE 를 읽은 뒤, 항목을 채우기 «전» (채움의 `tlb_set_fast` 가 감시 비트를 본다) */
static inline void ptw_walk(UINT32 cr3, UINT32 lin, UINT32 pde)
{
    if (!ptw_active()) return;
    const UINT32 cf = cr3 & 0xFFFFF000u, pdi = lin >> 22;
    if (cf != g_ptw_cr3) {
        if (g_ptw_n[g_pgw_cur]) { ptw_untrust(PTWF_CR3); return; }
        g_ptw_cr3 = cf;
    }
    ptw_mark(cf, PTW_R_PD);
    if (g_ptw_full) return;
    if ((pde & 1u) && !(pde & 0x80u)) ptw_mark(pde & 0xFFFFF000u, PTW_R_PT | pdi);
    g_ptw_live_pdi[g_pgw_cur][pdi >> 3] |= (UINT8)(1u << (pdi & 7));
    g_ptw_pde_seen[g_pgw_cur][pdi] = pde | 0x20u;                 /* §pde-same — 걷기가 곧 A 를 세운다 (xlate_set_a) */
}
/* §ptw-pae — PAE 걷기가 «다 있음» 으로 끝난 뒤 · 채우기 «전».  PDPT 프레임 · PD 프레임 (PDPTE 자리) · PT 프레임 (단위) */
static inline void ptw_walk_pae(UINT32 cr3, UINT32 lin, UINT32 pde_a, UINT32 pde)
{
    if (!ptw_active()) return;
    const UINT32 key = cr3 & 0xFFFFFFE0u, u = lin >> 21;
    if (key != g_ptw_cr3) {
        if (g_ptw_n[g_pgw_cur]) { ptw_untrust(PTWF_CR3); return; }
        g_ptw_cr3 = key;
    }
    ptw_mark(key & 0xFFFFF000u, PTW_R_PDPT);
    if (g_ptw_full) return;
    ptw_mark(pde_a & 0xFFFFF000u, PTW_R_PD | ((lin >> 30) << 11));
    if (g_ptw_full) return;
    if (!(pde & 0x80u)) ptw_mark(pde & 0xFFFFF000u, PTW_R_PT | u);
    g_ptw_live_pdi[g_pgw_cur][u >> 3] |= (UINT8)(1u << (u & 7));
    g_ptw_pde_seen[g_pgw_cur][u] = pde | 0x20u;
}
static inline BOOLEAN ptw_live(unsigned c, UINT32 pdi) { return (g_ptw_live_pdi[c][pdi >> 3] >> (pdi & 7)) & 1u; }
static inline void ptw_pend_pdi(UINT32 pdi) { if (ptw_live(g_pgw_cur, pdi)) { g_ptw_pend_pdi[pdi >> 3] |= (UINT8)(1u << (pdi & 7)); g_ptw_pend_pdi_any = TRUE; } }
/* 안 도는 맥락 — 그 자리에서 그 맥락의 창에서 뗀다 (그 맥락으로 돌아오는 것 자체가 비우기 사건이다) */
static void ptw_kill_other_lpg(unsigned c, UINT32 lpg)
{
    tlb_ent_t *t = &g_tlb[TLB_IDX(lpg)];                       /* §tlb-ctx — 그 맥락의 벌 (부른 쪽이 바꿔 두었다) */
    if (t->valid && t->tag == lpg) tlb_ent_kill(t);
    for (UINT32 i = 0; i < TLB_VICTIM_N; i++) if (g_tlb_victim[i].valid && g_tlb_victim[i].tag == lpg) g_tlb_victim[i].valid = 0;
    win_pg_unmap_lin_ctx(c, lpg);
}
/* §tlb-pdi — 지금 벌에서 PDE `pdi` 의 4 MB 를 든 칸을 전부 죽인다 (사슬만 걷는다 — 예전엔 1024 칸을 TLB_IDX 로 훑었다).
 *   `victims` 면 희생자 칸도.  JIT_PDI_CHECK=1 이면 예전 훑기로 남은 칸이 없는지 대조한다 (사슬이 칸을 놓치면 낡은 변환이
 *   CR3 뒤에도 산다 — 조용히 틀린 물리 페이지). */
static int g_pdi_check = -1;
static void tlb_kill_pdi(UINT32 pdi, BOOLEAN victims)
{
    TLB_PDI_EACH(pdi, i, tlb_ent_kill(&g_tlb[i]));
    if (victims)
        for (UINT32 i = 0; i < TLB_VICTIM_N; i++) if (g_tlb_victim[i].valid && (g_tlb_victim[i].tag >> 10) == pdi) g_tlb_victim[i].valid = 0;
    if (__builtin_expect(g_pdi_check != 0, 0)) {
        if (g_pdi_check < 0) { const char *e = getenv("JIT_PDI_CHECK"); g_pdi_check = (e && *e == '1') ? 1 : 0; if (!g_pdi_check) return;
                                serial_printf("[tlb-pdi] JIT_PDI_CHECK=1 — PDE 사슬 걷기 뒤 1024 칸 대조 켬\n"); }
        for (UINT32 j = 0; j < 1024u; j++) {
            const UINT32 lpg = (pdi << 10) | j;
            const tlb_ent_t *t = &g_tlb[TLB_IDX(lpg)];
            if (t->valid && t->tag == lpg) {
                serial_printf("[tlb-pdi] ★사슬이 놓친 칸: 벌 %u · PDE %x · 칸 %x · 태그 %x · pdi 그림자 %x\n",
                              (UINT64)tlb_set_idx(), (UINT64)pdi, (UINT64)TLB_IDX(lpg), (UINT64)lpg, (UINT64)g_ts->pdi[TLB_IDX(lpg)]);
                abort();
            }
        }
    }
}
/* §ptw-pae — 지금 벌에서 PDE 단위 u 를 든 칸을 죽인다.  2 단 = §tlb-pdi 그대로 · PAE = 4 MB 사슬 (u>>1) 에서 그 2 MB 만 */
static void tlb_kill_unit(UINT32 u, BOOLEAN victims)
{
    if (!g_mmu_pae) { tlb_kill_pdi(u, victims); return; }
    TLB_PDI_EACH(u >> 1, i, if ((g_tlb[i].tag >> 9) == u) tlb_ent_kill(&g_tlb[i]));
    if (victims)
        for (UINT32 i = 0; i < TLB_VICTIM_N; i++) if (g_tlb_victim[i].valid && (g_tlb_victim[i].tag >> 9) == u) g_tlb_victim[i].valid = 0;
    if (__builtin_expect(g_pdi_check < 0, 0)) { const char *e = getenv("JIT_PDI_CHECK"); g_pdi_check = (e && *e == '1') ? 1 : 0; }
    if (__builtin_expect(g_pdi_check > 0, 0))
        for (UINT32 j = 0; j < 512u; j++) {
            const UINT32 lpg = (u << 9) | j;
            const tlb_ent_t *t = &g_tlb[TLB_IDX(lpg)];
            if (t->valid && t->tag == lpg) { serial_printf("[tlb-pdi] ★PAE 단위 %x 에서 놓친 칸 %x\n", (UINT64)u, (UINT64)lpg); abort(); }
        }
}
/* whole: 0 = PTE i0..i1 하나씩 · 1 = PDE 가 바뀜 (4 MB 통째) · 2 = PTE 쓰기가 많다 — 4 MB 통째 + 보관 열쇠 지움 (§ptw-bulk) */
static void ptw_kill_other(unsigned c, UINT32 pdi, UINT32 i0, UINT32 i1, int whole)
{
    if (!ptw_live(c, pdi)) return;
    tlb_set_t *const sv = g_ts;
    tlb_set_use(&g_tlb_sets[c]);
    tlb_xgen_bump();
    if (whole) {
        if (g_win_pg_on) {                                      /* §shadow-pt — 그 맥락 창의 칸 PT (2 단 둘 · PAE 하나) 를 통째로 보관 */
            const UINT32 h0 = g_mmu_pae ? pdi : pdi * 2u, nh = g_mmu_pae ? 1u : 2u;
            g_pk_batch++;
            for (unsigned u = 0; u < 2u; u++)
                for (UINT32 h = h0; h < h0 + nh; h++) {
                    if (whole == 2) g_pgw_akey[pgw_k(c, u)][h] = 0;   /* 지금 맥락의 뭉뚱그린 대기와 같다 */
                    pgw_park(pgw_k(c, u), h);
                }
            pk_batch_end();
        }
        tlb_kill_unit(pdi, TRUE);                               /* §tlb-pdi — 그 맥락의 벌 (위에서 바꿔 두었다) */
    }
    else       { for (UINT32 i = i0; i <= i1; i++) ptw_kill_other_lpg(c, ptw_unit_lpg(pdi, i)); }
    tlb_set_use(sv);
    g_ptw_kill_other++;
}
/* §pde-same — 맥락 c 의 산 PDE 단위 u (PD 프레임 f 의 칸 i) 가 «본 값 그대로» 인가 */
static inline BOOLEAN ptw_pde_same(unsigned c, UINT32 f, UINT32 i, UINT32 u)
{
    if (!ptw_live(c, u)) return FALSE;
    if (g_mmu_pae ? mem_read64((f << 12) + i * 8u) != (UINT64)g_ptw_pde_seen[c][u]
                  : mem_read32((f << 12) + i * 4u) != g_ptw_pde_seen[c][u]) return FALSE;
    g_ptw_pde_same++;
    return TRUE;
}
/* §ptw-pae — 쓰기 [off, off+len) 가 프레임 f 를 PDPT 로 쓰는 맥락의 PDPT 32 B 에 닿나 */
static BOOLEAN ptw_pdpt_hit(UINT32 f, UINT32 off, UINT32 len, UINT8 cm)
{
    for (unsigned c = 0; c < PGW_NCTX; c++) {
        if (!(cm & (1u << c))) continue;
        const UINT32 key = c == g_pgw_cur ? g_ptw_cr3 : g_pgw_cr3[c];
        if (key == ~0u || (key >> 12) != f) continue;
        if (off < (key & 0xFE0u) + 32u && off + len > (key & 0xFE0u)) return TRUE;
    }
    return FALSE;
}
/* ★§stale-tlb (12-12 · 조사용 · `JIT_STALE_TLB=1`) — 게스트가 PTE · PDE 를 바꾼 뒤 INVLPG · CR3 없이 그 페이지를 쓰는가.
 *   실기 (· HV) 는 그때 TLB 에 남은 옛 변환을 쓴다 — Win98 VMM 의 FlushMappedCacheBlock 같은 «무효화 빠뜨림» 버그 사냥.
 *   감시 PT 쓰기가 지금 맥락의 항목을 낡게 만들면 그 항목의 빠른 길을 빼 (변환은 그대로 — 실기처럼 낡은 채 쓴다) 다음 접근이
 *   xlate · xlate_data 의 적중 갈래로 오게 하고, 거기서 PDE · PTE 를 다시 읽어 캐시와 다르면 찍는다.  창 (링 0 VM) 은 이 길을
 *   안 지나므로 `JIT_RING0=0` 과 함께 쓴다.  감시를 못 믿는 동안 (g_ptw_full) 은 못 본다. */
static int g_stale_chk = -1;
static UINT64 g_stale_n, g_stale_marks, g_stale_checks;
static inline BOOLEAN stale_on(void)
{
    if (__builtin_expect(g_stale_chk < 0, 0)) { const char *e = getenv("JIT_STALE_TLB"); g_stale_chk = (e && *e == '1'); }
    return g_stale_chk > 0;
}
static void stale_strip(tlb_ent_t *t)
{
    if (t->valid && t->fast) { t->fast = 0; tlb_tags_refresh(t); }
    if (!(++g_stale_marks & (g_stale_marks - 1u)) && g_stale_marks >= 64u)
        serial_printf("[jit] §stale-tlb: 빠른 길 뺀 항목 %lu · 적중 검사 %lu · 낡은 변환 사용 %lu\n", g_stale_marks, g_stale_checks, g_stale_n);
}
static void stale_mark_lpg(UINT32 lpg)
{
    tlb_ent_t *t = &g_tlb[TLB_IDX(lpg)];
    if (t->valid && t->tag == lpg) stale_strip(t);
    for (UINT32 i = 0; i < TLB_VICTIM_N; i++) if (g_tlb_victim[i].valid && g_tlb_victim[i].tag == lpg) stale_strip(&g_tlb_victim[i]);
}
static void stale_mark_unit(UINT32 u)
{
    for (UINT32 i = 0; i < TLB_N; i++) if (g_tlb[i].valid && ptw_unit(g_tlb[i].tag) == u) stale_strip(&g_tlb[i]);
    for (UINT32 i = 0; i < TLB_VICTIM_N; i++) if (g_tlb_victim[i].valid && ptw_unit(g_tlb_victim[i].tag) == u) stale_strip(&g_tlb_victim[i]);
}
static void stale_report(void) { if (g_stale_chk > 0) serial_printf("[jit] §stale-tlb: 낡은 변환 사용 %lu 번 · 빠른 길 뺀 항목 %lu\n", g_stale_n, g_stale_marks); }
static void stale_check(const jit_cpu_t *c, const tlb_ent_t *h, UINT32 lin, unsigned kind)
{
    if (h->large || !h->pte_a || g_mmu_pae) return;
    g_stale_checks++;
    const UINT32 pde = mem_read32(h->pde_a), pte = mem_read32(h->pte_a);
    if ((pde & 1u) && (pde & 0xFFFFF000u) == (h->pte_a & 0xFFFFF000u) && (pte & 1u) && (pte & 0xFFFFF000u) == h->frame) return;
    static UINT32 seen[512]; static UINT32 nseen;
    const UINT32 ip = (UINT32)c->rip, cs = (UINT32)c->seg[VM_SEG_CS].selector;
    if (!g_stale_n++) atexit(stale_report);
    for (UINT32 i = 0; i < nseen; i++) if (seen[i] == (ip ^ (cs << 20) ^ (lin & 0xFFFFF000u))) return;
    if (nseen < 512u) seen[nseen++] = ip ^ (cs << 20) ^ (lin & 0xFFFFF000u);
    serial_printf("[jit] §stale-tlb #%lu %a CS:EIP=%x:%x CPL%u lin=%x · 캐시 프레임 %x · 지금 PDE %x PTE %x (@%x) · CR3 %x\n",
                  g_stale_n, (UINT64)(UINTN)(kind == 0 ? "인출/시스템" : kind == 1 ? "읽기" : "쓰기"), (UINT64)cs, (UINT64)ip,
                  (UINT64)c->cpl, (UINT64)lin, (UINT64)h->frame, (UINT64)pde, (UINT64)pte, (UINT64)h->pte_a, (UINT64)(UINT32)c->cr3);
}
static void ptw_note_frame(UINT32 f, UINT32 off, UINT32 len)
{
    const UINT32 r = g_ptw_role[f];
    const UINT8  cm = g_ptw_cmask[f];
    const UINT32 sh = g_mmu_pae ? 3u : 2u, i0 = off >> sh, i1 = (off + len - 1u) >> sh;
    const UINT32 ub = (r & PTW_R_SLOT) >> 2;                   /* PAE PD: 단위 = PDPTE 자리 × 512 + 칸 (2 단은 0) */
    g_ptw_writes++;
    if ((r & PTW_R_PDPT) && ptw_pdpt_hit(f, off, len, cm)) { ptw_untrust(PTWF_PDPT); return; }
    if (!(r & (PTW_R_PD | PTW_R_PT))) return;                  /* PDPT 만 — 남의 PDPT 쓰기 (같은 슬랩 프레임) */
    if (r & PTW_R_PT) pk_pt_write(f, i0, i1);                 /* §shadow-pt — 보관 PT 는 바로 (안 쓰이는 PT 라 대기가 없다) */
    if (g_coh > 0 && (r & PTW_R_PT) && !(r & PTW_R_MULTI)) coh_note(f, r & PTW_R_IDX, i0, i1);   /* §coh */
    if (g_coh > 0 && (r & PTW_R_PD)) coh_note_pd(f, i0, i1);                                     /* §coh — PDE */
    if (r & PTW_R_MULTI) { ptw_untrust(PTWF_MULTI); return; }
    for (unsigned c = 0; c < PGW_NCTX; c++) {
        if (!(cm & (1u << c))) continue;
        if (c != g_pgw_cur) {
            if (r & PTW_R_PD) for (UINT32 i = i0; i <= i1; i++) if (!ptw_pde_same(c, f, i, ub + i)) ptw_kill_other(c, ub + i, 0, 0, TRUE);
            /* ★§ptw-bulk (11-30) — PTE 쓰기가 많으면 지금 맥락 (아래 · 대기를 PDE 로 뭉뚱그림) 과 같이 4 MB 통째로.  하나씩
             *   떼면 한 페이지 통째 알림 (HV 구간의 더티 페이지 — A/D 만 바뀌어도 온다) 이 1024 번 · ~27 µs 였다 (§5.18). */
            if (r & PTW_R_PT) ptw_kill_other(c, r & PTW_R_IDX, i0, i1, i1 - i0 >= 32u ? 2 : 0);
            continue;
        }
        if (r & PTW_R_PD) for (UINT32 i = i0; i <= i1; i++) if (!ptw_pde_same(c, f, i, ub + i)) { ptw_pend_pdi(ub + i); if (stale_on()) stale_mark_unit(ub + i); }
        if (r & PTW_R_PT) {
            const UINT32 pdi = r & PTW_R_IDX;
            if (!ptw_live(c, pdi)) continue;
            if (stale_on()) for (UINT32 i = i0; i <= i1; i++) stale_mark_lpg(ptw_unit_lpg(pdi, i));   /* §stale-tlb */
            if (i1 - i0 >= 32u || g_ptw_npend + (i1 - i0 + 1u) > PTW_PEND) { ptw_pend_pdi(pdi); g_ptw_pend_bulk[pdi >> 3] |= (UINT8)(1u << (pdi & 7)); continue; }
            for (UINT32 i = i0; i <= i1; i++) {
                const UINT32 lpg = ptw_unit_lpg(pdi, i);
                if (g_ptw_npend && g_ptw_pend[g_ptw_npend - 1u] == lpg) continue;   /* PAE 항목의 반쪽 둘 (상위 · 하위 4 B 쓰기) */
                g_ptw_pend[g_ptw_npend++] = lpg;
            }
        }
    }
}
/* command.h `dc_note_write` — 감시 프레임에 C 쓰기가 «끝난 뒤» (걸치면 프레임마다) */
void ptw_note_write(UINT32 gpa, UINT32 size)
{
    if (g_ptw_self || !ptw_active()) return;
    const UINT64 end = (UINT64)gpa + (size ? size : 1u);
    for (UINT64 a = gpa; a < end; ) {
        const UINT64 fe = (a & ~0xFFFull) + 0x1000u, e = end < fe ? end : fe;
        const UINT32 f = (UINT32)(a >> 12);
        if (f < g_ptw_nf && (g_ptw_bits[f >> 3] & (1u << (f & 7)))) ptw_note_frame(f, (UINT32)(a & 0xFFFu), (UINT32)(e - a));
        a = e;
    }
}
static void ptw_kill_lpg(UINT32 lpg)
{
    tlb_ent_t *t = &g_tlb[TLB_IDX(lpg)];
    if (t->valid && t->tag == lpg) tlb_ent_kill(t);
    win_pg_unmap_lin(lpg);
}
/* 지금 맥락의 대기를 무효화한다 (소프트 TLB 칸 · 희생자 · 지금 맥락의 창) */
static void ptw_pend_apply(void)
{
    if (!g_ptw_npend && !g_ptw_pend_pdi_any) return;         /* 대기가 비었다 — 같은 값 CR3 의 흔한 경우 (태스크 전환마다) */
    tlb_xgen_bump();                                          /* §tlb-ctx — 무효화할 것이 있다: 변환 세대 (게이트 캐시 열쇠) */
    for (UINT32 i = 0; i < TLB_VICTIM_N; i++) {               /* 희생자 (16 칸) — 대기에 든 페이지 · PDE 면 죽인다 */
        tlb_ent_t *v = &g_tlb_victim[i];
        BOOLEAN hit;
        if (!v->valid) continue;
        hit = (g_ptw_pend_pdi[ptw_unit(v->tag) >> 3] >> (ptw_unit(v->tag) & 7)) & 1u;
        for (UINT32 j = 0; j < g_ptw_npend && !hit; j++) hit = (g_ptw_pend[j] == v->tag);
        if (hit) v->valid = 0;
    }
    for (UINT32 i = 0; i < g_ptw_npend; i++) ptw_kill_lpg(g_ptw_pend[i]);
    g_ptw_kill_pg += g_ptw_npend;
    g_ptw_npend = 0;
    g_pk_batch++;
    for (UINT32 b = 0; b < sizeof g_ptw_pend_pdi; b++) {
        if (!g_ptw_pend_pdi[b]) continue;
        for (UINT32 k = 0; k < 8u; k++) {
            if (!(g_ptw_pend_pdi[b] & (1u << k))) continue;
            const UINT32 pdi = b * 8u + k;
            /* §shadow-pt — 창은 칸 둘 (2 MB × 2) 의 PT 를 통째로 보관 (PTE 쓰기를 뭉뚱그린 대기면 보관 못 한다 — 하나씩 뗀다) ·
             *   소프트 TLB 는 예전처럼 1024 칸 */
            if (g_win_pg_on) for (unsigned u = 0; u < 2u; u++) {
                const unsigned kw = pgw_k(g_pgw_cur, u);
                const UINT32 h0 = g_mmu_pae ? pdi : pdi * 2u, nh = g_mmu_pae ? 1u : 2u;   /* §ptw-pae */
                for (UINT32 h = h0; h < h0 + nh; h++) {
                    if (g_ptw_pend_bulk[b] & (1u << k)) g_pgw_akey[kw][h] = 0;
                    pgw_park(kw, h);
                }
            }
            tlb_kill_unit(pdi, FALSE);                        /* §tlb-pdi — 희생자는 위에서 이미 */
            g_ptw_kill_pdi++;
        }
        g_ptw_pend_pdi[b] = 0; g_ptw_pend_bulk[b] = 0;
    }
    pk_batch_end();
    g_ptw_pend_pdi_any = FALSE;
}
/* MOV CR3 — 같은 값.  아키텍처: 비전역 항목을 전부 버린다.  감시가 믿을 만하면 «바뀐 것만» 버린다 — 나머지는 다시 걸어도
 *   같은 변환이다 (A/D 도: 게스트가 A/D 를 지웠다면 그것도 쓰기라 대기에 있다). */
void tlb_cr3_reload(void)
{
    coh_clear_all();                                           /* §coh — CR3 쓰기 = 전역 아닌 TLB 전부 */
    if (!ptw_active()) { g_ptw_reload_full++; tlb_flush_xlate(); return; }
    ptw_pend_apply();
    g_tlb_flush_gen++;                                         /* §tlb-cross — 게스트는 아키텍처적으로 TLB 를 버렸다 (HV 쪽도) */
    g_ptw_reload_part++;
}
/* §win-ctx — 맥락 c 를 비운다 (창 둘 · 감시).  창 PT 는 통째로 0 (붙인 수와 무관 — 드물다: 맥락이 모자랄 때만) */
static void pgw_ctx_drop(unsigned c)
{
    if (g_pgw_n) {
        for (UINT32 i = 0; i < g_pgw_list_n; i++) {
            const UINT32 k = g_pgw_list[i] >> 20, lpg = g_pgw_list[i] & 0xFFFFFu;
            const UINT32 m = g_pgw_map[k][lpg];
            if ((k == pgw_k(c, 0) || k == pgw_k(c, 1)) && m) { pgw_rev_del(m >> 12, ((k << 20) | lpg) + 1u); g_pgw_map[k][lpg] = 0; g_pgw_n--; }
        }
        r0_win_clear(pgw_k(c, 0)); r0_win_clear(pgw_k(c, 1));
    }
    for (unsigned u = 0; u < 2u; u++) if (g_pgw_akey[pgw_k(c, u)]) memset(g_pgw_akey[pgw_k(c, u)], 0, 2048u * sizeof(UINT32));   /* §shadow-pt */
    for (unsigned u = 0; u < 2u; u++) memset(g_pgw_lg[pgw_k(c, u)], 0, sizeof g_pgw_lg[0]);                                         /* §win-large */
    ptw_ctx_drop(c);
    g_pgw_cr3[c] = ~0u;
}
/* INVLPG m (§invlpg-lin) — 그 선형 페이지만: 소프트 TLB 칸 · 희생자 · 지금 맥락의 창.  4 MB 페이지(PSE)면 같은 4 MB 의
 *   대형 항목도 (SDM: m 을 담은 페이지의 항목 «전부»).  안 도는 맥락은 안 건드린다 — PCID 없는 실기에는 그 항목이 아예 없고,
 *   우리 쪽 그 창들은 §ptw 감시가 맞춰 둔다.  나머지 항목은 낡은 채 산다 (§TLB — 실기도 그 페이지만 버린다). */
UINT64 g_ptw_invlpg_pg;
void tlb_invlpg_page(UINT32 lin, BOOLEAN pse)
{
    const UINT32 lpg = lin >> 12;
    tlb_ent_t *t = &g_tlb[TLB_IDX(lpg)];
    if (g_coh_n) { if (pse) { for (UINT32 j = 0; j < g_coh_n; ) { if ((g_coh_ent[j].lpg >> 10) == (lpg >> 10)) g_coh_ent[j] = g_coh_ent[--g_coh_n]; else j++; } } else coh_clear_lpg(lpg); coh_clear_lpg(0x80000000u | (lpg >> 10)); }   /* §coh */
    if (__builtin_expect(g_ptw_on < 0, 0)) ptw_init();
    if (g_ptw_on <= 0) { tlb_flush_xlate(); return; }
    tlb_xgen_bump();
    if (t->valid && t->tag == lpg) tlb_ent_kill(t);
    for (UINT32 i = 0; i < TLB_VICTIM_N; i++) if (g_tlb_victim[i].valid && g_tlb_victim[i].tag == lpg) g_tlb_victim[i].valid = 0;
    win_pg_unmap_lin(lpg);
    if (pse && g_win_pg_on) {                                  /* §win-large — 그 페이지가 든 큰 페이지의 칸 (2 단 4 MB = 칸 둘 · PAE 2 MB = 하나) */
        const UINT32 h0 = g_mmu_pae ? (lpg >> 9) : (lpg >> 10) * 2u, nh = g_mmu_pae ? 1u : 2u;
        for (unsigned u = 0; u < 2u; u++) {
            const unsigned k = pgw_k(g_pgw_cur, u);
            for (UINT32 h = h0; h < h0 + nh; h++)
                if ((g_pgw_lg[k][h >> 3] >> (h & 7)) & 1u) {
                    g_pgw_lg[k][h >> 3] &= (UINT8)~(1u << (h & 7));
                    for (UINT32 i = 0; i < 512u; i++) if (g_pgw_map[k][(h << 9) | i]) pgw_unmap(k, (h << 9) | i);
                    g_pgw_lg_invlpg++;
                }
        }
    }
    if (pse) {
        const UINT32 pdi = lpg >> 10;
        for (UINT32 j = 0; j < 1024u; j++) {
            tlb_ent_t *u = &g_tlb[TLB_IDX((pdi << 10) | j)];
            if (u->valid && u->large && (u->tag >> 10) == pdi) tlb_ent_kill(u);   /* §pse-split — 같은 4 MB 의 조각 전부 */
        }
    }
    g_tlb_flush_gen++;                                         /* §tlb-cross — HV 쪽 TLB 도 */
    g_ptw_invlpg_pg++;
}
/* §win-ctx — 지금 맥락을 c 로: 모드 표의 PG 창 · 지금 GS base (VM 안이면 곧바로 — 블록이 이어서 접근한다) */
static void pgw_select(unsigned c)
{
    const UINT64 os = r0_win_base(pgw_k(g_pgw_cur, 0)), ou = r0_win_base(pgw_k(g_pgw_cur, 1));
    const UINT64 ns = r0_win_base(pgw_k(c, 0)), nu = r0_win_base(pgw_k(c, 1));
    const UINT64 oz = g_win_gs[7], nz = g_zdw_on ? r0_win_base(pgw_kz(c)) : nu;
    g_win_gs[4] = ns; g_win_gs[5] = nu; g_win_gs[7] = nz;
    if (g_win_gs_cur == os) g_win_gs_cur = ns; else if (g_win_gs_cur == ou) g_win_gs_cur = nu; else if (g_win_gs_cur == oz) g_win_gs_cur = nz;
    if (g_r0_in) __asm__ volatile(JIT_WRSEGBASE : : "r"(g_win_gs_cur) : "memory");   /* §win-fs */
    g_pgw_base[0] = ns; g_pgw_base[1] = nu;
    g_pgw_cur = c;
}
static void tlb_soft_kill_all(void);
/* MOV CR3 — 값이 바뀐다.  아키텍처: 비전역 항목 전부.  창과 소프트 TLB(§tlb-ctx)는 맥락마다 두고 바꿔 끼운다 — 떠나는 맥락의
 *   대기는 먼저 치른다 (돌아올 때 낡은 변환이 있으면 안 된다).  새 맥락 칸을 내주면 그 칸의 창·벌을 버린다. */
void tlb_cr3_switch(UINT32 oldv, UINT32 newv)
{
    const UINT32 o = ptw_cr3_key(oldv), n = ptw_cr3_key(newv);   /* §ptw-pae — PAE 는 PDPT 주소 */
    unsigned c;
    coh_clear_all();                                           /* §coh */
    if (!g_win_pg_on || !ptw_active() || o == n) { g_ptw_sw_full++; tlb_flush_xlate(); return; }
    ptw_pend_apply();
    g_tlb_flush_gen++; g_ptw_sw++;
    g_pgw_cr3[g_pgw_cur] = o; g_pgw_lru[g_pgw_cur] = ++g_pgw_tick;
    for (c = 0; c < PGW_NCTX; c++) if (c != g_pgw_cur && g_pgw_cr3[c] == n) break;
    if (c < PGW_NCTX) g_pgw_sw_hit++;
    else {
        for (c = 0; c < PGW_NCTX; c++) if (c != g_pgw_cur && g_pgw_cr3[c] == ~0u) break;
        if (c == PGW_NCTX) {                                   /* 빈 칸이 없다 — LRU 를 비운다 */
            UINT64 best = ~0ull;
            for (unsigned i = 0; i < PGW_NCTX; i++) if (i != g_pgw_cur && g_pgw_lru[i] < best) { best = g_pgw_lru[i]; c = i; }
            g_pgw_sw_evict++;
        }
        pgw_ctx_drop(c);
        tlb_set_use(&g_tlb_sets[c]); tlb_set_kill();          /* §tlb-ctx — 그 칸의 벌 */
        g_pgw_cr3[c] = n;
        g_pgw_sw_miss++;
    }
    pgw_select(c);
    tlb_set_use(&g_tlb_sets[c]); g_tlb_sets[c].used = 1u;      /* §tlb-ctx — 지금 벌 */
    g_ptw_cr3 = n;
}
#define PTW_NV (11u + PTWF_N)
static void ptw_line(const char *pfx, const UINT64 *v)
{
    serial_printf("[jit] %s§ptw: 같은 값 CR3 — 바뀐 것만 %lu · 통째로 %lu | 값 바뀜 — 맥락 바꿔 끼우기 %lu (있던 맥락 %lu · 새 맥락 %lu · 쫓아냄 %lu) · 통째로 %lu"
                  " | 감시 쓰기 %lu → 죽인 페이지 %lu · PDE %lu · 다른 맥락 %lu | 새 감시 %lu · 지금 %u"
                  " | 못 믿음: 넘침 %lu · 공유 PT %lu · RAM 밖 %lu · 다른 CR3 %lu · VM 왕복 %lu · PDPT %lu%s\n",
                  pfx, v[0], v[1], v[6], v[7], v[8], v[9], v[10], v[2], v[3], v[4], v[11], v[5], g_ptw_n[g_pgw_cur],
                  v[12], v[13], v[14], v[15], v[16], v[17], g_mmu_pae ? " (PAE)" : "");
}
static void ptw_vals(UINT64 *v)
{
    v[0] = g_ptw_reload_part; v[1] = g_ptw_reload_full; v[2] = g_ptw_writes; v[3] = g_ptw_kill_pg; v[4] = g_ptw_kill_pdi; v[5] = g_ptw_marks;
    v[6] = g_ptw_sw; v[7] = g_pgw_sw_hit; v[8] = g_pgw_sw_miss; v[9] = g_pgw_sw_evict; v[10] = g_ptw_sw_full;
    v[11] = g_ptw_kill_other;
    for (unsigned i = 0; i < PTWF_N; i++) v[12 + i] = g_ptw_why[i];
}
void ptw_stats_delta(void)
{
    static UINT64 p[PTW_NV + 1u];
    UINT64 v[PTW_NV + 1u], d[PTW_NV + 1u];
    if (g_ptw_on <= 0) return;
    ptw_vals(v);
    for (unsigned i = 0; i < PTW_NV + 1u; i++) { d[i] = v[i] - p[i]; p[i] = v[i]; }
    ptw_line("Δ ", d);
    {   static UINT64 q;                                       /* §pde-same */
        if (g_ptw_pde_same != q) serial_printf("[jit] Δ §pde-same: 같은 값 PDE 쓰기 (대기 안 함) %lu\n", g_ptw_pde_same - q);
        q = g_ptw_pde_same; }
    {   extern UINT64 g_ptw_invlpg_pg; static UINT64 q;
        if (g_ptw_invlpg_pg != q) serial_printf("[jit] Δ §invlpg-lin: INVLPG (그 페이지만) %lu\n", g_ptw_invlpg_pg - q);
        q = g_ptw_invlpg_pg; }
}
static void ptw_report(void)
{
    UINT64 v[PTW_NV + 1u];
    if (g_ptw_on <= 0) return;
    ptw_vals(v);
    ptw_line("", v);
}
/* §pte-watch — 감시 프레임에 쓰기가 왔다 (쓴 «뒤»).  세대를 올려 그 프레임에 기댄 장치 항목을 모두 재검증으로 보내고,
 *   감시도 푼다 — 아직 PT 면 재검증(`tlb_dev_watch`)이 다시 걸고, 데이터로 재사용된 프레임이면 안 걸려 RAM 빠른 길을
 *   되찾는다.  ★이미 W 없이 선 항목에 W 를 돌려준다 — 안 그러면 방금 쓴 그 항목이 퇴출될 때까지 느린 길에 남는다.
 *   돌려주기만 한다 (죽이지 않는다): 호출자가 항목을 쥔 채 여기로 올 수 있다. */
static inline void pte_watch_give_w(tlb_ent_t *t)
{
    if (t->valid && t->hostpg && !t->region && (t->fast & TLB_FAST_R) && !(t->fast & TLB_FAST_W)) {
        t->fast |= TLB_FAST_W;
        tlb_tags_refresh(t);
    }
}
void pte_watch_release(UINT32 f)
{
    const UINT32 frame = f << 12;
    g_pte_framebits[f >> 3] &= (UINT8)~(1u << (f & 7));
    pte_gen_bump();
    if (sg_frame_prot(frame) || ptw_frame(frame) || !mem_fast_hostptr(frame, TRUE)) return;   /* 다른 금지가 남았다 · 쓰기 못 하는 프레임 */
    if (g_ptw_wgen && f < g_ptw_nf) g_ptw_wgen[f] = g_ptw_epoch;   /* §ptw — 쓰기 빠른 길을 줬다 (`tlb_set_fast` 와 같다) */
    TLB_SETS_EACH(
        TLB_FRAME_EACH(frame, i, pte_watch_give_w(&g_tlb[i]));
        for (UINT32 i = 0; i < TLB_VICTIM_N; i++) if (g_tlb_victim[i].frame == frame) pte_watch_give_w(&g_tlb_victim[i]));
}
/* §pte-watch — 장치 항목의 감시 세대를 정한다 (채움·재검증 뒤).  PG 면 PTE 가 사는 프레임을 쓰기 금지한다 — 그
 *   프레임을 든 RAM 항목은 쓰기 빠른 길을 잃고(`tlb_set_fast` 가 W 를 안 준다), 느린 길의 쓰기가 `pte_watch_release`
 *   로 세대를 올려 이 값과 어긋나고, 장치 착지는 일반 길(PTE 되읽기)로 간다.  PG=0 이면 PTE 가 없다 — 현재 세대 그대로.
 *   감시할 수 없으면 (4 MB 페이지 · RAM 밖 PT) 0. */
static UINT32 tlb_dev_watch(tlb_ent_t *t)
{
    if (!t->region || t->large) return 0;          /* §smc-guard 3b — 코드 페이지 항목(호스트 포인터 + 영역)도 감시한다 */
    if (t->pte_a) {
        UINT32 frame = t->pte_a & ~0xFFFu, f = frame >> 12;
        if (!g_pte_framebits || f >= (g_dc_maxline >> 5)) return 0;
        if (!(g_pte_framebits[f >> 3] & (1u << (f & 7)))) {
            g_pte_framebits[f >> 3] |= (UINT8)(1u << (f & 7));
            g_pte_prot_n_mark++;
            /* 이미 이 프레임을 쓰기 가능으로 든 항목을 죽인다 (다시 채우면 W 없이 선다).  `t` 는 채우는 중이다 —
             * 그림자 칸이 옛 주인의 프레임을 들고 있을 수 있어 건너뛴다. */
            TLB_SETS_EACH(TLB_FRAME_EACH(frame, i, if (&g_tlb[i] != t) tlb_ent_kill(&g_tlb[i])); tlb_victim_kill_frame(frame, frame + 0x1000u));   /* §tlb-ctx — 모든 벌 */
            win_pg_flush_frames(frame, (UINT64)frame + 0x1000u);   /* §win-pg — 그 프레임의 쓰기 사상도 (다시 붙이면 읽기 전용) */
        }
    }
    return g_pte_gen;
}
void tlb_dev_rewatch(tlb_ent_t *t) { t->wgen = tlb_dev_watch(t); }   /* §proc 잎 — 일반 길이 검증한 뒤 */
static void tlb_set_fast(tlb_ent_t *t, UINT32 frame)
{
    UINT8 *pr = mem_fast_hostptr(frame & ~0xFFFu, FALSE);
    UINT8 *pwr = pr ? mem_fast_hostptr(frame & ~0xFFFu, TRUE) : NULL;   /* 소프트 EPT 가 쓰기를 허락하나 (PAM 읽기 전용 섀도 · ROM 이면 NULL) */
    UINT8 *pw = (pwr && !pte_frame_prot(frame) && !sg_frame_prot(frame) && !ptw_frame(frame)) ? pwr : NULL;   /* §pte-watch · §smc-guard · §ptw — 금지 프레임 */
    t->hostpg = pr;
    t->fast   = (UINT8)(pr ? (TLB_FAST_R | (pw ? TLB_FAST_W : 0u)) : 0u);
    if (pw && g_ptw_wgen && (frame >> 12) < g_ptw_nf) g_ptw_wgen[frame >> 12] = g_ptw_epoch;   /* §ptw — 쓰기 빠른 길을 줬다 */
    t->region = pr ? NULL : mmio_region_lookup(frame & ~0xFFFu);   /* §proc — 장치 프레임의 영역을 «한 번» */
    /* ★§split-owner — 장치 항목의 영역 하나가 읽기·쓰기 둘 다의 착지다 (DEV 태그).  그 프레임의 읽기 주인과 쓰기 주인이 다르면
     *   영역을 안 든다 (태그 없음 → 접근마다 느린 길이 `region_for` 로 고른다).  자리: 페이서 판의 §win-pace 영역은 «직접 사상»
     *   A0000 페이지를 맡는데, 글꼴 올리기 상태 (읽기 직접 · 쓰기 트랩 — perm R-) 에서 읽기 쪽 조회가 win-pace 를 주자 쓰기까지
     *   `win_pace_write` 로 가서 VRAM 에 선형으로 박혔다 — VGA 평면 파이프라인을 건너뛰어 글꼴이 chain-4 꼴로 흩어짐 (Debian JIT
     *   콜드 부팅 · console-setup · 12-02).  HV 와 페이서 끈 판은 win-pace 영역이 없어 안 보였다. */
    if (t->region && t->region != mmio_region_lookup_w(frame & ~0xFFFu)) t->region = NULL;
    if (pr) {
        /* §smc-guard 3b — 강제 모드 코드 페이지: 쓰기는 장치 직행 (공용체가 ipage·wgen 으로).  ★쓰기 가능한 RAM 일 때만 —
         *   직행 처리기(`sg_cp_write`)는 `guest_pages[]` 에 바로 쓰므로, PAM 읽기 전용 섀도(VGA·시스템 BIOS 의 코드 페이지)에
         *   걸면 «버려야 할» 쓰기가 ROM 바이트를 덮는다 (JemmEx I=TEST 가 C3000 을 «RAM» 으로 보고 VGA BIOS 를 깼다 →
         *   NeoPaint 정지, 86Box 는 정상, 2026-10-03).  그런 페이지는 일반 느린 길 → MMIO(PAM 쓰기 버림). */
        if (g_sg_region && sg_frame_prot(frame) && pwr) {
            t->region = g_sg_region;
            t->ipage  = frame & g_a20_mask & ~0xFFFu;
            t->wgen   = tlb_dev_watch(t);
        }
    } else {
        t->ipage  = t->region ? ((frame & g_a20_mask & ~0xFFFu) + mmio_region_delta(t->region)) : 0u;   /* 내부 페이지 기준 */
        t->wgen   = tlb_dev_watch(t);         /* §pte-watch */
    }
    tlb_tags_refresh(t);                      /* §tlb-tags — 채움의 마지막 단계 */
}


static BOOLEAN tlb_ad_fresh(tlb_ent_t *t, BOOLEAN is_write);

/* Guest-linear → physical for a `w`-byte access.  Identity when paging off
 * (CR0.PG=0); otherwise walks the guest page tables (reused from mmio.c).
 * Returns FALSE on a cross-page access (caller falls back — rare) or a
 * non-present page.  guest_lin_to_phys reads CR3 from the live vcpu, which
 * equals cached c->cr3 (jit never mutates CR3 — MOV CR3 falls back). */
/* Guest-linear → physical using the CACHED control regs (c->cr0/cr3/cr4), NOT
 * guest_lin_to_phys(vcpu,...) which VMREADs CR0+CR3(+CR4) on EVERY call.  The
 * jit loads those once at entry (§2.1) and never mutates them mid-burst (MOV
 * CR0/CR3/CR4 fall back, ending the burst), so the cache is always valid — and
 * the page-table walk reads only guest memory (guest_pages[]), no VM round-trip.
 * This is the hot path: fetch15 calls it up to 15×/instruction, plus every
 * memory operand / stack / gate-frame access.  CR0.PG bit31, CR4.PSE bit4. */
/* ★A20: every physical address the CPU emits passes through g_a20_mask (see
 * guest/a20.h).  With the gate closed, bit 20 is forced low and accesses above
 * 1 MB wrap into the megabyte below — the behaviour HIMEM.SYS probes for before
 * installing itself.  Masking here covers BOTH the PG=0 identity path (real
 * mode, where A20 actually matters) and the paged paths; the fast hostpg route
 * that bypasses this function is covered in tlb_set_fast, and a gate change
 * flushes the TLB so nothing cached under the old mask survives. */
/* ★★§tlb-identity — PG=0 에서도 TLB 를 채운다 (2026-09-17, 모드 축 분리).
 *
 * 전에는 PG=0 이 identity 만 돌려주고 TLB 를 안 채웠고, 그래서 JIT 접근 꼬리의 첫 검사가
 * `CR0.PG off → slow` 였다 — 실모드 DOS·비페이징 확장기에서는 **모든** 메모리 접근이 느린 길
 * (C 왕복 + flush-8 + R8–R11 대피)로 갔다.  identity 항목을 채워 두면 같은 꼬리 바이트가
 * PG=0 에서도 빠른 길을 탄다 — 꼬리에 PG 축이 필요 없고 검사도 사라진다.
 *   tag = lin>>12 · frame = (lin & a20) & ~FFF · rw=us=1 · A=D=1 (페이지 표가 없으니 되쓸 것도 없다)
 *   · large=0 · pte_a=pde_a=0 · fast 는 `tlb_set_fast`(정적 RAM 만 — 레거시 창 A0000–FFFFF·MMIO 는
 *   여전히 느린 길 = 장치).
 * ★수명: PG 토글(`cr_store`)·A20 토글(a20.c)·CR3/CR4·HV 왕복의 CR 변화(run.c `tlb_stale`)가 전부
 *   `tlb_flush_all` 이라 identity 항목이 페이징 켜진 뒤까지 살 수 없다.  PG=1 의 C 경로
 *   (`tlb_ad_fresh` — pte_a 를 되읽는다)는 PG=0 에서 불리지 않는다. */
static void tlb_fill_identity(UINT32 lin)
{
    tlb_ent_t *t = &g_tlb[TLB_IDX(lin >> 12)];
    UINT32 frame = (lin & g_a20_mask) & 0xFFFFF000u;
    /* ★§id-refill (12-11 · 대조 벤치 J2) — 이미 이 페이지의 항등 항목이면 다시 채우지 않는다.  장치 페이지 (B8000 텍스트 VRAM) 는 빠른 길이
     *   없어 접근마다 느린 길 → `xlate`/`xlate_data` → 여기를 지났고, 채움 전체 (`tlb_set_fast` 의 `mem_fast_hostptr` 두 번 · 영역 조회 ·
     *   `win_note_identity`) 가 DOS TopBench JIT 링 0 표본의 ~45 % 였다.  항목의 내용은 프레임의 백킹 · 권한 · 보호로 정해지고 그것이
     *   바뀌는 자리는 모두 TLB 를 비우거나 그 항목을 죽인다 (위 ★수명 · `mem_fast_hostptr` 머리) — 살아 있는 같은 항목이면 다시 채워도 같다.
     *   감시 세대 (`wgen`) 는 장치 잎이 따로 다시 건다 (jit.c `tlb_dev_rewatch`). */
    if (t->valid && t->tag == (lin >> 12) && t->frame == frame && !t->large && !t->pte_a) return;
    tlb_victim_put(t, lin >> 12);
    t->valid = 1; t->tag = lin >> 12; t->frame = frame; t->large = 0; tlb_frame_note(t);
    t->pte_a = 0; t->pde_a = 0; t->large = 0;
    t->rw = 1; t->us = 1; t->accessed = 1; t->dirty = 1;
    tlb_set_fast(t, frame);
    if (g_win_on) win_note_identity(t);                       /* §win0 — PG=0 채움이 창 페이지도 같이 */
}
/* ★★§pse-split (2026-11-29 · DESIGN-P4-CLASS §10) — 4 MB PSE 페이지를 실리콘처럼 4 KB 조각으로 TLB 에 담는다.
 *   전에는 큰 페이지 항목이 `frame` = 4 MB 베이스 · `fast = 0` 이라 그 범위의 접근이 «전부» C 로 갔다 (TinyCore 부팅의 느린 구간:
 *   접근의 72.8 % 가 느린 길 · 그 거의 전부 «4M» — JIT_STATS=mem).  Linux · XP 가 커널 직결 사상을 4 MB 페이지로 짓는다.
 *   조각 = 태그 lin>>12 (원래도 4 KB 태그) · 프레임 = PDE 베이스 | (lin & 3FF000) · `large = 1` 은 표지로 남는다:
 *     · A/D 가 PDE 에 있다 (`pte_a = 0` · `pde_a`) — D 는 첫 쓰기가 PDE 에 세운다 (`tlb_large_touch_d`).
 *     · INVLPG 가 PDE 단위로 죽인다 (`tlb_invlpg` 의 pse 고리 — 같은 PDE 의 칸을 모두).
 *     · 장치 프레임 · 코드 페이지 쓰기 · 창 사상은 아직 뺀다 (`tlb_tags_refresh`).
 *   빠른 길 자격은 4 KB 항목과 같은 `tlb_set_fast` (RAM · SMC 보호 · §pte-watch · §ptw 감시 프레임). */
static void tlb_fill_large_f(tlb_ent_t *t, UINT32 frame, UINT32 lin, UINT32 pde, UINT32 pde_a);
static void tlb_fill_large(tlb_ent_t *t, UINT32 lin, UINT32 pde, UINT32 pde_a)
{
    tlb_fill_large_f(t, (pde & 0xFFC00000u) | (lin & 0x003FF000u), lin, pde, pde_a);
}
/* the 4 KB slice `frame` of a large page (4 MB PSE · 2 MB PAE) — PDE flags (low dword) and its address for A/D */
static void tlb_fill_large_f(tlb_ent_t *t, UINT32 frame, UINT32 lin, UINT32 pde, UINT32 pde_a)
{
    t->valid = 1; t->tag = lin >> 12; t->frame = frame; t->large = 1; tlb_frame_note(t);
    t->pte_a = 0; t->pde_a = pde_a;
    t->rw = (UINT8)((pde >> 1) & 1u); t->us = (UINT8)((pde >> 2) & 1u);
    t->accessed = 1; t->dirty = (UINT8)((pde >> 6) & 1u);   /* PDE 의 A 는 부른 자리가 세웠다 · D 는 PDE 의 값 */
    tlb_set_fast(t, frame);
}
/* 4 MB 조각에 쓰기 — 실리콘은 PDE 의 D 를 세운다 (A 도).  이미 1 이면 쓰지 않는다 (우리 걷기의 되쓰기 — §ptw 대기에 안 적는다). */
static void tlb_large_touch_d(tlb_ent_t *t)
{
    if (t->dirty) return;
    UINT32 pde = mem_read32(t->pde_a);
    if ((pde & 0x60u) != 0x60u) { g_ptw_self = 1; mem_write32(t->pde_a, pde | 0x60u); g_ptw_self = 0; }
    t->dirty = 1;
    tlb_tags_refresh(t);
}
/* 페이지 표 항목의 A 를 세운다 (이미 1 이면 쓰지 않는다) — 우리 걷기의 되쓰기라 §ptw 대기에 안 적는다. */
static inline void xlate_set_a(UINT32 ent_a, UINT32 ent)
{
    if (!(ent & 0x20u)) { g_ptw_self = 1; mem_write32(ent_a, ent | 0x20u); g_ptw_self = 0; }
}
/* ★§pae-jit (DESIGN-P4-CLASS C4 (가) · 12-02) — PAE 걷기 (SDM 4.4): PDPTE (CR3[31:5] · lin[31:30]) → PDE (lin[29:21] · 8 B) →
 *   PTE (lin[20:12] · 8 B) · PDE.PS = 2 MB 페이지 (CR4.PSE 와 무관).  권한 (R/W · U/S) 은 PDE ∧ PTE — PAE 의 PDPTE 에는 없다.
 *   A/D 는 항목의 하위 4 바이트에 있어 2 단과 같은 32 비트 되쓰기가 그대로 맞다.
 *   ★아키텍처와 다른 점 하나: PDPTE 는 실칩에서 CR3 적재 때 레지스터로 캐시된다 — 우리는 걷기마다 메모리에서 읽는다 (CR3 를 다시
 *     싣지 않고 PDPT 를 고친 뒤 «옛 값» 을 기대하는 게스트는 없다고 본다 · HV ↔ JIT 넘김에 PDPTE 를 옮길 필요도 없다).
 *   지원 밖 (→ -1 · 호출자가 VM 으로): 4 GB 위 프레임 · 상위 예약 비트 (NX 없는 CPU 의 비트 63 포함 — 실칩은 RSVD #PF) ·
 *   PDPTE 예약 비트 · 2 MB PDE 의 20:13. */
typedef struct { UINT32 pde_a, pte_a; UINT64 pde, pte; BOOLEAN large; } pae_walk_t;
static int pae_walk(const jit_cpu_t *c, UINT32 lin, pae_walk_t *w)
{
    const UINT64 hi = 0xFFFFFFFF00000000ull;
    g_mmu_pae = 1;
    UINT64 pdpte = mem_read64(((UINT32)c->cr3 & 0xFFFFFFE0u) + ((lin >> 30) & 3u) * 8u);
    if (!(pdpte & 1u)) return 0;
    if (pdpte & (hi | 0x1E6u)) return -1;
    w->pde_a = ((UINT32)pdpte & 0xFFFFF000u) + ((lin >> 21) & 0x1FFu) * 8u;
    w->pde = mem_read64(w->pde_a);
    if (!(w->pde & 1u)) return 0;
    if (w->pde & hi) return -1;
    if (w->pde & 0x80u) { w->large = TRUE; return (w->pde & 0x1FE000u) ? -1 : 1; }
    w->large = FALSE;
    w->pte_a = ((UINT32)w->pde & 0xFFFFF000u) + ((lin >> 12) & 0x1FFu) * 8u;
    w->pte = mem_read64(w->pte_a);
    if (!(w->pte & 1u)) return 0;
    if (w->pte & hi) return -1;
    return 1;
}
static BOOLEAN xlate_pae(UINT32 lin, const pae_walk_t *w, UINT32 *phys)
{
    tlb_ent_t *t = &g_tlb[TLB_IDX(lin >> 12)];
    const UINT32 pde = (UINT32)w->pde;
    tlb_victim_put(t, lin >> 12);
    if (w->large) {
        *phys = ((pde & 0xFFE00000u) | (lin & 0x001FFFFFu)) & g_a20_mask;
        xlate_set_a(w->pde_a, pde);
        tlb_fill_large_f(t, (pde & 0xFFE00000u) | (lin & 0x001FF000u), lin, pde | 0x20u, w->pde_a);
        return TRUE;
    }
    const UINT32 pte = (UINT32)w->pte;
    *phys = ((pte & 0xFFFFF000u) | (lin & 0xFFFu)) & g_a20_mask;
    xlate_set_a(w->pde_a, pde);
    xlate_set_a(w->pte_a, pte);
    t->valid = 1; t->tag = lin >> 12; t->frame = (pte & 0xFFFFF000u); t->large = 0; tlb_frame_note(t);
    t->pte_a = w->pte_a; t->pde_a = w->pde_a; t->large = 0;
    t->rw = (UINT8)((pde >> 1) & (pte >> 1) & 1u);
    t->us = (UINT8)((pde >> 2) & (pte >> 2) & 1u);
    t->accessed = 1; t->dirty = (UINT8)((pte >> 6) & 1u);
    tlb_set_fast(t, pte & 0xFFFFF000u);
    return TRUE;
}
BOOLEAN xlate(const jit_cpu_t *c, UINT32 lin, UINT32 w, UINT32 *phys)  /* de-static: jit/fpu.c */
{
    if (((lin & 0xFFFu) + w) > 0x1000u) return FALSE;                              /* spans a page */
    if (!(c->cr0 & (1ull << 31))) { tlb_fill_identity(lin); *phys = lin & g_a20_mask; return TRUE; }  /* PG=0: identity (+TLB) */
    if (__builtin_expect(g_coh_n != 0, 0)) coh_use(c, lin, 0);   /* §coh */
    tlb_ent_t *h = tlb_lookup(lin);                             /* stale-frame-safe (§TLB) */
    if (h && !tlb_ad_fresh(h, FALSE)) h = NULL;                 /* §AD-fresh → full walk */
    if (h) {
        if (__builtin_expect(g_stale_chk > 0, 0)) stale_check(c, h, lin, 0);   /* §stale-tlb */
        *phys = (h->frame | (lin & 0xFFFu)) & g_a20_mask;       /* §pse-split — 큰 페이지 조각도 4 KB 프레임 */
        return TRUE;
    }
    if (c->cr4 & 0x20u) {                                        /* §pae-jit */
        pae_walk_t pw;
        if (pae_walk(c, lin, &pw) <= 0) return FALSE;            /* not present (· unsupported — see pae_walk) */
        ptw_walk_pae((UINT32)c->cr3, lin, pw.pde_a, (UINT32)pw.pde);   /* §ptw-pae — 채우기 «전» */
        return xlate_pae(lin, &pw, phys);
    }
    g_mmu_pae = 0;
    UINT32 cr3 = (UINT32)c->cr3;
    UINT32 pde_a = (cr3 & 0xFFFFF000u) + ((lin >> 22) & 0x3FF) * 4u;
    UINT32 pde = mem_read32(pde_a);
    if (!(pde & 1u)) return FALSE;                               /* PDE not present */
    ptw_walk(cr3, lin, pde);                                     /* §ptw — 채우기 «전» */
    tlb_ent_t *t = &g_tlb[TLB_IDX(lin >> 12)];
    tlb_victim_put(t, lin >> 12);
    if ((pde & 0x80u) && (c->cr4 & (1ull << 4))) {               /* 4MB PSE large page — §pse-split 조각 */
        *phys = ((pde & 0xFFC00000u) | (lin & 0x003FFFFFu)) & g_a20_mask;
        xlate_set_a(pde_a, pde);
        tlb_fill_large(t, lin, pde | 0x20u, pde_a);
        return TRUE;
    }
    UINT32 pte_a = (pde & 0xFFFFF000u) + ((lin >> 12) & 0x3FF) * 4u;
    UINT32 pte = mem_read32(pte_a);
    if (!(pte & 1u)) return FALSE;                               /* PTE not present */
    *phys = ((pte & 0xFFFFF000u) | (lin & 0xFFFu)) & g_a20_mask;
    /* 채움 — 맨 xlate 는 인출·스택·기술자·IDT·TSS 접근의 변환이다.  실기는 어느 접근이든 TLB 를 채우며 PDE·PTE 의 A 를
     *   세우므로 여기서도 세운다 (PDE 먼저 — 걷는 순서).  D 는 PTE 의 값을 그대로 캐시한다 (실기 TLB 항목이 D 를 든다 —
     *   SDM 4.10.2.2): 0 이면 빚진 채 두고 첫 쓰기가 PTE 를 다시 걷는다 (`tlb_touch_ad` · §AD-fresh), 1 이면 빚이 없다. */
    xlate_set_a(pde_a, pde);
    xlate_set_a(pte_a, pte);
    t->valid = 1; t->tag = lin >> 12; t->frame = (pte & 0xFFFFF000u); t->large = 0; tlb_frame_note(t);
    t->pte_a = pte_a; t->pde_a = pde_a; t->large = 0;
    t->rw = (UINT8)((pde >> 1) & (pte >> 1) & 1u);
    t->us = (UINT8)((pde >> 2) & (pte >> 2) & 1u);
    t->accessed = 1; t->dirty = (UINT8)((pte >> 6) & 1u);
    tlb_set_fast(t, pte & 0xFFFFF000u);
    return TRUE;
}

/* Fetch an 8-byte descriptor at linear `lin`, handling a 4KB page straddle:
 * a GDT/LDT base is only 8-byte aligned, so a descriptor can span a page
 * boundary, and the hot xlate() refuses any access that crosses a page
 * ((off&0xFFF)+w > 0x1000 → FALSE).  A real CPU reads the straddling
 * descriptor fine; without this every descriptor whose offset lands in the
 * last 7 bytes of a page would needlessly fall back to the VM (or, in pure
 * TEST mode, halt).  Returns FALSE only on a genuine paging miss. */
dview_t g_dview;   /* §dview */
void dview_note_(UINT32 lin, UINT32 phys)
{
    if (g_dview.n >= 6u || !gpa_in_ram(phys & ~0xFFFu, 0x1000u)) return;
    g_dview.lpg[g_dview.n] = lin >> 12; g_dview.h[g_dview.n] = guest_pages[phys >> 12]; g_dview.n++;
}
BOOLEAN read_desc8(jit_cpu_t *c, UINT32 lin, UINT8 d[8])
{
    UINT32 lo = lin & 0xFFFu;
    if (g_dview.n) { const UINT8 *h = dview_find(lin, 8u); if (h) { __builtin_memcpy(d, h, 8); return TRUE; } }   /* §dview */
    if (lo + 8u <= 0x1000u) {                         /* common: within one page */
        UINT32 phys;
        if (!xlate(c, lin, 8, &phys)) return FALSE;
        dview_note(lin, phys);                         /* §dview */
        /* ★폭은 정본을 따른다 — 86Box x86seg.c read_descriptor() 는 dword 두 번
         * (`readmeml(0,addr)` / `readmeml(0,addr+4)`)으로 읽는다.  바이트 8 회는
         * mem_read8 의 gpa_in_ram 경계검사와 guest_pages 인덱싱을 8 번 되풀이한다 —
         * 이 갈래는 «같은 페이지 안» 이 이미 보장돼 있고 디스크립터는 8 바이트
         * 정렬(sel & 0xFFF8)이라 폭만 넓히면 값이 완전히 같다.
         * 왜 여기가 문제인가: Win16 far 포인터 코드(공명전 경로탐색)는 노드마다
         * les/far call/retf 를 내고, 그 전부가 이 함수를 지난다 — 실측으로 les 하나가
         * 호스트 ~310 사이클이었다(2026-08-26). */
        UINT32 w0 = mem_read32(phys), w1 = mem_read32(phys + 4u);
        d[0] = (UINT8)w0;         d[1] = (UINT8)(w0 >> 8);
        d[2] = (UINT8)(w0 >> 16); d[3] = (UINT8)(w0 >> 24);
        d[4] = (UINT8)w1;         d[5] = (UINT8)(w1 >> 8);
        d[6] = (UINT8)(w1 >> 16); d[7] = (UINT8)(w1 >> 24);
        return TRUE;
    }
    UINT32 n0 = 0x1000u - lo;                          /* bytes before the boundary */
    UINT32 p0, p1;
    if (!xlate(c, lin, n0, &p0)) return FALSE;
    if (!xlate(c, lin + n0, 8u - n0, &p1)) return FALSE;
    for (UINT32 i = 0; i < n0; i++)      d[i] = mem_read8(p0 + i);
    for (UINT32 i = n0; i < 8u; i++)     d[i] = mem_read8(p1 + (i - n0));
    return TRUE;
}

/* Write back one byte of a descriptor (accessed/busy bit) at linear lin+idx,
 * re-translating that single byte so a page straddle is handled.  Best-effort:
 * a paging miss here is silently skipped (the read already succeeded, so this
 * only loses the A/B side-effect — never observed since the descriptor table
 * is resident). */
void write_desc_byte(jit_cpu_t *c, UINT32 lin, UINT32 idx, UINT8 val)
{
    /* §wwatch — descriptor A/D writeback is a real guest store on a path of its
     * own; without this the watch would call it "nobody wrote it". */
    wwatch_store(lin + idx, 1, val, c->seg[VM_SEG_CS].selector, (UINT32)c->rip,
                 (UINT32)c->gpr[0], (UINT32)c->gpr[1], (UINT32)c->gpr[2]);
    UINT32 phys;
    if (xlate(c, lin + idx, 1, &phys)) mem_write8(phys, val);
}

/* Data-access translation with #PF classification + accessed/dirty maintenance.
 * The cheap hot xlate above is present-bit only (fetch path, fault-blind); a
 * genuine DATA access must additionally enforce the R/W (vs CR0.WP) and U/S
 * permission rules and, on a fault, record the #PF for the CPU-accurate
 * in-jit vectoring.  Mirrors Bochs cpu/paging.cc translate_linear:
 *   - effective R/W and U/S = AND of the PDE and PTE bits (two-level walk)
 *   - supervisor write to a read-only page faults ONLY when CR0.WP=1
 *   - on success, set A in PDE+PTE (and D in PTE for a write) and write back
 * Returns: PG_OK (*phys valid), PG_FAULT (g_pgflt set), PG_FALLBACK (spanning /
 * PSE large page / paging off — caller keeps its existing xlate path).  err
 * bits: P(0)=protection-vs-not-present, W(1)=write access, U(2)=user access. */
static pg_res_t pg_fault(UINT32 lin, UINT16 err)
{
    g_pgflt_cr2 = lin; g_pgflt_err = err; g_pgflt_set = TRUE;
    return PG_FAULT;
}
/* 시스템 읽기(서술자 테이블)가 `xlate` 에서 페이지 없음으로 실패했을 때의 #PF 를 세운다 —
 * 암묵적 슈퍼바이저 읽기 · P=0 이라 오류 코드 0 (Bochs system_read_* 는 CPL 0 으로 짚는다).
 * CR2 = [lin, lin+w) 중 처음 빠진 페이지: 첫 바이트가 있으면 걸친 다음 페이지의 머리. */
void pg_fault_sys_read(jit_cpu_t *c, UINT32 lin)
{
    UINT32 phys;
    pg_fault(xlate(c, lin, 1, &phys) ? (lin & ~0xFFFu) + 0x1000u : lin, 0);
}
/* Set the accessed (PDE+PTE) and, on a write, dirty (PTE) bits once per page,
 * re-reading the live entries so a locked RMW matches HW.  Tracked in the TLB
 * entry so the dirtied RAM equals the walk-every-time path byte-for-byte. */
static void tlb_touch_ad(tlb_ent_t *t, BOOLEAN is_write)
{
    if (!t->accessed) {
        UINT32 pde = mem_read32(t->pde_a);
        if (!(pde & 0x20u)) { g_ptw_self = 1; mem_write32(t->pde_a, pde | 0x20u); g_ptw_self = 0; }
        UINT32 pte = mem_read32(t->pte_a);
        if (!(pte & 0x20u)) { g_ptw_self = 1; mem_write32(t->pte_a, pte | 0x20u); g_ptw_self = 0; }
        t->accessed = 1;
    }
    if (is_write && !t->dirty) {
        UINT32 pte = mem_read32(t->pte_a);
        if (!(pte & 0x40u)) { g_ptw_self = 1; mem_write32(t->pte_a, pte | 0x40u); g_ptw_self = 0; }
        t->dirty = 1;
    }
    tlb_tags_refresh(t);                                       /* §tlb-tags */
}


/* §AD-fresh — an entry that still OWES a memory A/D update (D for a write through
 * an entry filled while the PTE's D was 0) cannot serve a stale frame.  Hardware performs that update as part of the access: it re-reads the
 * PTE (the locked RMW that sets A / D), so a PTE rewritten since the entry was
 * filled is seen right there.  An entry whose A/D is already settled owes no
 * memory traffic and DOES keep serving the stale translation — which is the
 * behaviour SR/JemmEx's self-overlapping page-table stack depends on (§TLB).
 *
 * Concretely: EMM386 remaps the B8000 UMB/EMS window with a `rep movsd` over the
 * page table and returns to V86 WITHOUT an INVLPG/CR3 reload; TB35 had just
 * scanned that window, and its next access must see the new frames — on HW, on 86Box, and under the hypervisor it does.  Without this,
 * the guest's font/UMB traffic lands in the VGA text window instead of the EMS
 * frame and no Hangul glyph is ever drawn. */
BOOLEAN tlb_ad_fresh_pub(tlb_ent_t *t, BOOLEAN is_write);   /* §proc 잎 — 아래 정의 */
static BOOLEAN tlb_ad_fresh(tlb_ent_t *t, BOOLEAN is_write)
{
    if (t->large) return TRUE;
    /* DEVICE-backed frame (legacy A0000-FFFFF hole / MMIO): never served from a
     * cached translation without re-checking the PTE.  The reference emulator
     * (86Box mem.c addreadlookup/addwritelookup) only ever caches RAM-backed
     * translations — a device frame re-translates on every access — and that is
     * exactly what keeps a V86 monitor's window remap honest: EMM386 rewrites the
     * B8000 UMB/EMS PTEs with a `rep movsd` and returns to V86 with NO INVLPG /
     * CR3 reload, so a cached identity->VGA translation would otherwise outlive
     * the remap and swallow every byte the guest writes to its EMS frame (TB35:
     * logo drawn, not one Hangul glyph).  One PTE dword re-read, only for frames
     * that are not plain RAM. */
    /* ★«장치» = 읽기 백킹이 없는 프레임 (2026-09-17).  전에는 «A0000~FFFFF 범위 ∨ MMIO 등록» 이라
     *   PAM 섀도/ROM 읽기까지 매 접근 PTE 를 되읽었다 (실측: 채움이 창당 350 만). */
    BOOLEAN dev = (t->hostpg == NULL);
    if (!dev && t->accessed && (!is_write || t->dirty)) return TRUE;
    UINT32 pte = mem_read32(t->pte_a);
    if ((pte & 1u) && (pte & 0xFFFFF000u) == t->frame) {
        if (dev) t->wgen = tlb_dev_watch(t);                   /* §pte-watch — 되읽어 같았다: 감시를 다시 건다 */
        return TRUE;
    }
    win_pg_unmap_lin(t->tag);                                  /* §win-pg — 창의 그 페이지도 낡았다 */
    tlb_ent_kill(t);                                           /* remapped since fill → re-walk */
    return FALSE;
}

BOOLEAN tlb_ad_fresh_pub(tlb_ent_t *t, BOOLEAN is_write) { return tlb_ad_fresh(t, is_write); }   /* §proc 잎 */

/* Same check for the STRING path, whose address translation goes through the bare
 * xlate (no D, no permission check): invalidate a stale entry BEFORE str_probe
 * translates, so the gpa it commits to is the re-walked one. */
void tlb_ad_probe(jit_cpu_t *c, UINT32 lin, BOOLEAN is_write)
{
    if (!(c->cr0 & (1ull << 31))) return;
    tlb_ent_t *t = tlb_lookup(lin);
    if (t) (void)tlb_ad_fresh(t, is_write);
}
/* String-op A/D maintenance.  MOVS/STOS/LODS resolve their operand addresses via
 * str_probe -> the bare xlate() (present bit only, sets A when it fills but never
 * D, so both endpoints can be probed before committing).  Real hardware sets Dirty
 * on a write, so maintain A/D at the actual load/store COMMIT here -- the same once-per-page writeback the
 * non-string data path (xlate_data) already does, keeping the dirtied RAM
 * byte-identical to walk-every-time.  No-op under PG=0.  Re-walks on a TLB miss
 * (a str_probe of the other operand may have evicted this slot) so A/D is never
 * dropped; tlb_touch_ad re-reads the live PTE and writes only unset bits, so the
 * refill stays idempotent.  Skips PSE large pages (D lives in the PDE; CR4.PSE-
 * gated and str_probe's bare xlate handles them without a PTE address). */
void str_touch_ad(jit_cpu_t *c, UINT32 lin, BOOLEAN is_write)
{
    if (!(c->cr0 & (1ull << 31))) return;              /* PG=0: no page tables */
    tlb_ent_t *t = tlb_lookup(lin);
    if (!t) { UINT32 phys; if (!xlate(c, lin, 1, &phys)) return; t = tlb_lookup(lin); }
    if (t && !t->large) tlb_touch_ad(t, is_write);
    else if (t && is_write) tlb_large_touch_d(t);       /* §pse-split — 4 MB 조각: D 는 PDE 에 */
}

pg_res_t xlate_data(jit_cpu_t *c, UINT32 lin, UINT32 w,
                           BOOLEAN is_write, UINT32 *phys)
{
    if (((lin & 0xFFFu) + w) > 0x1000u) return PG_FALLBACK;        /* spanning → caller's split path (preserves the legacy behavior for paging on AND off) */
    if (!(c->cr0 & (1ull << 31))) { tlb_fill_identity(lin); *phys = lin & g_a20_mask; return PG_OK; }   /* PG=0: identity (+TLB, §tlb-identity) */
    UINT8  wp   = (c->cr0 & (1ull << 16)) ? 1u : 0u;
    UINT8  uacc = (c->cpl == 3) ? 1u : 0u;                         /* user-mode access? */
    UINT16 ecode = (UINT16)((is_write ? 2u : 0u) | (uacc ? 4u : 0u));

    /* TLB hit: permission-check against the CACHED effective rw/us (the stale
     * translation HW would still serve), promote A/D, return the cached frame —
     * NO re-walk, so a PTE rewrite since fill is invisible (§TLB). */
    if (__builtin_expect(g_coh_n != 0, 0)) coh_use(c, lin, is_write ? 2u : 1u);   /* §coh */
    tlb_ent_t *h = tlb_lookup(lin);
    if (h && !tlb_ad_fresh(h, is_write)) h = NULL;                 /* §AD-fresh → full walk */
    if (h) {
        if (h->large) {
            /* 4 MB 조각 (§pse-split) — 권한은 PDE 의 것 (`951b3723` 의 결함 갈래: 권한을 보기 «전» 에 물러서면 안 된다),
             *   쓰기면 PDE 의 D 를 세우고 조각의 4 KB 프레임으로 답한다 (전에는 PG_FALLBACK → 맨 xlate 가 다시 걸었다). */
            if (uacc && !h->us)                     return pg_fault(lin, (UINT16)(ecode | 1u));
            if (is_write && !h->rw && (uacc || wp)) return pg_fault(lin, (UINT16)(ecode | 1u));
            if (is_write) tlb_large_touch_d(h);
            *phys = (h->frame | (lin & 0xFFFu)) & g_a20_mask;
            return PG_OK;
        }
        if (uacc && !h->us)                  return pg_fault(lin, (UINT16)(ecode | 1u));
        if (is_write && !h->rw && (uacc || wp)) return pg_fault(lin, (UINT16)(ecode | 1u));
        if (__builtin_expect(g_stale_chk > 0, 0)) stale_check(c, h, lin, is_write ? 2u : 1u);   /* §stale-tlb */
        tlb_touch_ad(h, is_write);
        *phys = (h->frame | (lin & 0xFFFu)) & g_a20_mask;
        return PG_OK;
    }

    if (c->cr4 & 0x20u) {                                          /* §pae-jit — same rules as the 2-level path below */
        pae_walk_t pw;
        int r = pae_walk(c, lin, &pw);
        if (r < 0) return PG_FALLBACK;                             /* outside what we model → the VM */
        if (r == 0) return pg_fault(lin, ecode);                   /* not present at some level: P=0 */
        ptw_walk_pae((UINT32)c->cr3, lin, pw.pde_a, (UINT32)pw.pde);   /* §ptw-pae — 채우기 «전» */
        const UINT32 pde = (UINT32)pw.pde;
        tlb_ent_t *t = &g_tlb[TLB_IDX(lin >> 12)];
        if (pw.large) {
            UINT8 lrw = (UINT8)((pde >> 1) & 1u), lus = (UINT8)((pde >> 2) & 1u);
            if (uacc && !lus)                     return pg_fault(lin, (UINT16)(ecode | 1u));
            if (is_write && !lrw && (uacc || wp)) return pg_fault(lin, (UINT16)(ecode | 1u));
            UINT32 npde = pde | 0x20u | (is_write ? 0x40u : 0u);
            if (npde != pde) { g_ptw_self = 1; mem_write32(pw.pde_a, npde); g_ptw_self = 0; }
            tlb_victim_put(t, lin >> 12);
            tlb_fill_large_f(t, (pde & 0xFFE00000u) | (lin & 0x001FF000u), lin, npde, pw.pde_a);
            *phys = ((pde & 0xFFE00000u) | (lin & 0x001FFFFFu)) & g_a20_mask;
            return PG_OK;
        }
        const UINT32 pte = (UINT32)pw.pte;
        UINT8 rw = (UINT8)((pde >> 1) & (pte >> 1) & 1u), us = (UINT8)((pde >> 2) & (pte >> 2) & 1u);
        if (uacc && !us)                     return pg_fault(lin, (UINT16)(ecode | 1u));
        if (is_write && !rw && (uacc || wp)) return pg_fault(lin, (UINT16)(ecode | 1u));
        if (!(pde & 0x20u)) { g_ptw_self = 1; mem_write32(pw.pde_a, pde | 0x20u); g_ptw_self = 0; }
        UINT32 npte = pte | 0x20u | (is_write ? 0x40u : 0u);
        if (npte != pte) { g_ptw_self = 1; mem_write32(pw.pte_a, npte); g_ptw_self = 0; }
        tlb_victim_put(t, lin >> 12);
        t->valid = 1; t->tag = lin >> 12; t->frame = (pte & 0xFFFFF000u); t->large = 0; tlb_frame_note(t);
        t->pte_a = pw.pte_a; t->pde_a = pw.pde_a; t->large = 0; t->rw = rw; t->us = us;
        t->accessed = 1; t->dirty = (UINT8)((npte >> 6) & 1u);
        tlb_set_fast(t, pte & 0xFFFFF000u);
        *phys = ((pte & 0xFFFFF000u) | (lin & 0xFFFu)) & g_a20_mask;
        return PG_OK;
    }
    g_mmu_pae = 0;
    UINT32 cr3  = (UINT32)c->cr3;
    UINT32 pde_a = (cr3 & 0xFFFFF000u) + ((lin >> 22) & 0x3FF) * 4u;
    UINT32 pde   = mem_read32(pde_a);
    if (!(pde & 1u)) return pg_fault(lin, ecode);                  /* PDE not present: P=0 */
    ptw_walk(cr3, lin, pde);                                       /* §ptw — 채우기 «전» */
    if ((pde & 0x80u) && (c->cr4 & (1ull << 4))) {                 /* 4MB PSE → caller */
        /* ...but check permission FIRST — for a 4 MB page the PDE alone carries
         * R/W and U/S, and returning PG_FALLBACK before testing them is exactly
         * the presence-only hole `951b3723` closed on the string path. */
        UINT8 lrw = (UINT8)((pde >> 1) & 1u);
        UINT8 lus = (UINT8)((pde >> 2) & 1u);
        if (uacc && !lus)                       return pg_fault(lin, (UINT16)(ecode | 1u));
        if (is_write && !lrw && (uacc || wp))   return pg_fault(lin, (UINT16)(ecode | 1u));
        /* §pse-split — 채운다: PDE 의 A (쓰기면 D 도) 를 세우고 조각을 담는다. */
        {   UINT32 npde = pde | 0x20u | (is_write ? 0x40u : 0u);
            if (npde != pde) { g_ptw_self = 1; mem_write32(pde_a, npde); g_ptw_self = 0; }
            tlb_ent_t *t = &g_tlb[TLB_IDX(lin >> 12)];
            tlb_victim_put(t, lin >> 12);
            tlb_fill_large(t, lin, npde, pde_a); }
        *phys = ((pde & 0xFFC00000u) | (lin & 0x003FFFFFu)) & g_a20_mask;
        return PG_OK;
    }

    UINT32 pte_a = (pde & 0xFFFFF000u) + ((lin >> 12) & 0x3FF) * 4u;
    UINT32 pte   = mem_read32(pte_a);
    if (!(pte & 1u)) return pg_fault(lin, ecode);                  /* PTE not present: P=0 */

    /* permission violation → #PF with P=1 (page present).  R/W and U/S are the
     * AND of both levels; a supervisor write to RO faults only when WP=1; a
     * user access to a supervisor page faults; a user write needs both RW. */
    UINT8 rw = (UINT8)((pde >> 1) & (pte >> 1) & 1u);              /* effective writable */
    UINT8 us = (UINT8)((pde >> 2) & (pte >> 2) & 1u);              /* effective user-ok  */
    if (uacc && !us)                 return pg_fault(lin, (UINT16)(ecode | 1u));
    if (is_write && !rw && (uacc || wp))
                                     return pg_fault(lin, (UINT16)(ecode | 1u));

    /* access permitted: set A (PDE+PTE) and D (PTE on write), write back the
     * changed entries — the CPU does this as part of a successful translation
     * (Bochs touch).  The sweep compares dirtied RAM, so this must match HW. */
    if (!(pde & 0x20u)) { pde |= 0x20u; g_ptw_self = 1; mem_write32(pde_a, pde); g_ptw_self = 0; }   /* §ptw — 우리 A/D */
    UINT32 npte = pte | 0x20u | (is_write ? 0x40u : 0u);
    if (npte != pte) { g_ptw_self = 1; mem_write32(pte_a, npte); g_ptw_self = 0; }

    /* fill the TLB (data path: A/D already written back above) */
    tlb_ent_t *t = &g_tlb[TLB_IDX(lin >> 12)];
    tlb_victim_put(t, lin >> 12);
    t->valid = 1; t->tag = lin >> 12; t->frame = (pte & 0xFFFFF000u); t->large = 0; tlb_frame_note(t);
    t->pte_a = pte_a; t->pde_a = pde_a; t->large = 0; t->rw = rw; t->us = us;
    t->accessed = 1; t->dirty = (UINT8)((npte >> 6) & 1u);         /* PTE 의 D (이 쓰기가 세웠거나 이미 1) — 위 xlate 채움과 같다 */
    tlb_set_fast(t, pte & 0xFFFFF000u);

    *phys = ((pte & 0xFFFFF000u) | (lin & 0xFFFu)) & g_a20_mask;
    return PG_OK;
}

/* Page-SPANNING (split) linear data access — a real CPU performs an access that
 * straddles a page boundary transparently as two translations (Bochs
 * cpu/access.cc reads/writes the two pages separately); xlate's span guard only
 * exists because the two pages may map non-contiguously.  Validate EVERY byte's
 * translation first (so a non-present second page falls back with the guest
 * untouched — fault-order fidelity beyond that is the VM's job), then move the
 * bytes little-endian.  A byte landing in DEVICE memory routes through
 * mmio_try_access as its own byte-wide cycle — exactly the bus behavior: VGA's
 * 0xA0000–0xBFFFF window has 31 interior page boundaries, so a dword store at
 * e.g. 0xA0FFE is a legitimate spanning MMIO access (SR mode-13 fill), and a
 * word at 0x9FFFF straddles the RAM/window seam.  Differential mode
 * (g_jit_no_device) still rejects any device byte so the native single-step
 * takes the one device hit (→ DIFF_DEVICE), like the in-page paths.  w ≤ 8. */
/* `wr` — RMW 의 읽기: 쓰기 의도로 푼다 (§rmw-intent).  되쓰기에서야 폴트하면 본문이 이미 레지스터 · 플래그를 바꿨다. */
BOOLEAN lin_read_split(jit_cpu_t *c, UINT32 lin, UINT32 w, UINT64 *out, BOOLEAN wr)
{
    UINT32 g[8]; BOOLEAN m[8];
    if (w > 8) return FALSE;
    for (UINT32 i = 0; i < w; i++) {
        /* Classify per byte (xlate_data, not the bare xlate) so a straddle into a
         * not-present/protected page delivers #PF in-jit (g_pgflt = the
         * faulting byte's CR2 + P/W/U) instead of falling back to the VM — the
         * single-page lop_read path already does this; the span path now matches.
         * w=1 never re-spans, so PG_FALLBACK can't occur here. */
        if (xlate_data(c, lin + i, 1, wr, &g[i]) != PG_OK) return FALSE;
        m[i] = mmio_is_mmio(g[i], FALSE);
    }
    UINT64 v = 0;
    for (UINT32 i = 0; i < w; i++) {
        if (m[i]) {
            UINT32 mv = 0;
            const UINT8 *hp = mmio_direct_span(g[i], 1u, FALSE);      /* §vram-direct */
            if (hp) mv = *hp;
            else { jit_dev_enter(); mmio_try_access(g[i], FALSE, 1, &mv); jit_dev_leave(); }
            v |= (UINT64)(UINT8)mv << (8 * i);
        } else
            v |= (UINT64)mem_read8(g[i]) << (8 * i);
    }
    *out = v;
    return TRUE;
}
BOOLEAN lin_write_split(jit_cpu_t *c, UINT32 lin, UINT32 w, UINT64 val)
{
    UINT32 g[8]; BOOLEAN m[8];
    if (w > 8) return FALSE;
    for (UINT32 i = 0; i < w; i++) {
        /* Probe+classify every byte BEFORE any write (x86 takes the #PF before
         * committing a partial frame) — xlate_data sets g_pgflt on a straddle into
         * a bad page so the caller delivers in-jit, not falls back. */
        if (xlate_data(c, lin + i, 1, TRUE, &g[i]) != PG_OK) return FALSE;
        m[i] = mmio_is_mmio(g[i], TRUE);
    }
    /* 자기 블록 판정의 입력 — 물리 조각 둘 (페이지 경계에서 갈린다). */
    {   UINT32 n0 = 0x1000u - (lin & 0xFFFu); if (n0 > w) n0 = w;
        jit_last_store(g[0], n0);
        if (n0 < w) { g_last_store_gpa2 = g[n0]; g_last_store_len2 = w - n0; } }
    for (UINT32 i = 0; i < w; i++) {
        if (m[i]) {
            UINT32 mv = (UINT8)(val >> (8 * i));
            UINT8 *hp = mmio_direct_span(g[i], 1u, TRUE);             /* §vram-direct */
            if (hp) *hp = (UINT8)mv;
            else { jit_dev_enter(); mmio_try_access(g[i], TRUE, 1, &mv); jit_dev_leave(); }
        } else
            mem_write8(g[i], (UINT8)(val >> (8 * i)));
    }
    return TRUE;
}

/* ★Fetch-window validity (§straddle).  A fetch that could not read all 15 bytes
 * zero-fills the tail, and those zeros are INDISTINGUISHABLE from real code to the
 * decoder — `0F B7` (MOVZX, ≥3 bytes) truncated after 2 decodes as
 * `movzx eax,[eax]` and runs against a garbage EAX.  So the fetch has to say how
 * far it actually got, and the consumer has to refuse any instruction that reaches
 * past it (jit_translate) / raise the #PF the CPU would (run.c prologue).
 *
 * Valid only for the LAST fetch15 call — read them immediately after it.  Measured
 * 2026-08-15: Win95 1차 부팅이 KERNEL32 의 0137:BFF95FFE 에서 죽던 원인이 정확히
 * 이것이었다(다음 페이지 BFF96000 이 demand-paging 으로 아직 없음). */
UINT8  g_fetch_valid;    /* bytes actually fetched, 0..15                        */
UINT32 g_fetch_badlin;   /* linear address of the first UNFETCHABLE byte         */

/* Fetch 15 instruction bytes from CS:RIP through the page tables (identity
 * when paging off).  Per-byte translation handles a cross-page instruction;
 * a non-present page zero-fills the tail so the decoder sees a clean
 * terminator (byte 0 unmapped → all-zero → decode fails → fallback), and
 * g_fetch_valid/g_fetch_badlin record where the window ran out (§straddle). */
void fetch15(vcpu_t *v, const jit_cpu_t *c, UINT8 ib[15])  /* de-static: jit/fpu.c */
{
    fetch15_at(v, c, vm_seg_is_32bit(c->seg[VM_SEG_CS]) ? (c->rip & 0xFFFFFFFFu) : (c->rip & 0xFFFFu), ib);
}
/* §fetch-pf — 명령이 못 읽은 바이트(`g_fetch_badlin`)를 먹는다: 명령은 시작도 안 했고, CPU 는 그 선형 주소에서
 * #PF 를 낸다 (핸들러가 페이지를 올리면 IRET 이 명령을 첫 바이트부터 다시 페치한다).  디스패처 프롤로그와
 * `jit_run_one`(번역이 첫 명령에서 JEND_STRADDLE 로 끝났을 때 — 체인·엣지로 닿는 분기 목적지)이 이것 하나를 부른다. */
fetch_pf_t jit_fetch_pf(vcpu_t *v, jit_cpu_t *c, UINT32 bad_lin)
{
    UINT32 d;
    if (xlate_data(c, bad_lin, 1, FALSE, &d) != PG_FAULT) return FETCH_PF_NONE;
    return pg_deliver_fault(v, c) == STEP_OK ? FETCH_PF_DELIVERED : FETCH_PF_UNDELIVERED;
}
/* 같은 일을 CS 안의 «임의 오프셋» 에서 — 번역 루프가 블록 안의 다음 명령을 읽는다 (`c` 의 rip 은 안 본다). */
static void fetch15_core(vcpu_t *v, const jit_cpu_t *c, UINT64 off, UINT8 ib[15]);
static void fetch_garbage_probe(const jit_cpu_t *c, UINT64 off, UINT32 lin, const UINT8 *ib, BOOLEAN ok);
void fetch15_at(vcpu_t *v, const jit_cpu_t *c, UINT64 off, UINT8 ib[15]) { fetch15_core(v, c, off, ib); }
/* ★번역 루프의 인출 — 명령 바이트의 «자리» 를 돌려준다 (DESIGN-JIT-EMIT-C §9.1): 명령 시작에서 페이지 끝까지 16 B 이상 남은 RAM 페이지면
 *   호스트 페이지 안 포인터 (복사 없음 · 앞 명령이 변환한 페이지면 변환도 없음 — `pc` 는 블록마다 0 으로 시작).  아니면 (페이지 끝
 *   근처 · RAM 아닌 코드 페이지 · 못 읽는 페이지) `bounce` 에 지금처럼 15 B 를 읽고 그것을 돌려준다 (`g_fetch_valid` · `g_fetch_badlin`
 *   판정 그대로).  디코더는 어느 쪽이든 경계 검사 없이 15 B (+ 옵코드 뒤 한 바이트) 를 읽는다 — 그래서 직접 판은 16 B.
 *   번역 중 게스트 RAM 은 안 바뀐다 (쓰는 쪽은 vCPU 스레드뿐 — 디스크 작업자는 장치 버퍼만 채운다). */
const UINT8 *fetch15_blk(vcpu_t *v, const jit_cpu_t *c, UINT64 off, UINT8 bounce[15], fetch_pgc_t *pc)
{
    const UINT32 lin = (UINT32)(c->seg[VM_SEG_CS].base + off);
    if ((lin & 0xFFFu) + 16u <= 0x1000u) {
        BOOLEAN ram = (pc->host && (lin >> 12) == pc->lpg);
        if (!ram) {
            UINT32 phys;
            ram = (xlate(c, lin, 1, &phys) && gpa_in_ram(phys, 16u));
            if (ram) { pc->lpg = lin >> 12; pc->host = guest_pages[phys >> GUEST_PAGE_SHIFT]; }
        }
        if (ram) {
            const UINT8 *const ib = pc->host + (lin & 0xFFFu);
            g_fetch_valid = 15; g_fetch_badlin = 0;
            fetch_garbage_probe(c, off, lin, ib, TRUE);
            return ib;
        }
    }
    fetch15_core(v, c, off, bounce);
    return bounce;
}
static void fetch15_core(vcpu_t *v, const jit_cpu_t *c, UINT64 off, UINT8 ib[15])
{
    (void)v;
    vm_seg_t cs   = c->seg[VM_SEG_CS];
    UINT32   lin  = (UINT32)(cs.base + off);
    BOOLEAN  ok   = TRUE;
    g_fetch_valid = 15; g_fetch_badlin = 0;
    /* Fast path: the whole 15-byte window lies in ONE page → translate ONCE, then
     * read consecutive physical bytes (translation preserves the in-page offset,
     * so lin+i maps to phys+i).  Replaces the 15 per-byte xlate() calls — the
     * dominant miss-path fetch cost under paging (each xlate is a soft-TLB lookup
     * / page walk).  A page-not-present here fails the single byte 0 and zero-fills
     * the whole window, exactly as the per-byte path would (all 15 share the page). */
    if ((lin & 0xFFFu) + 15u <= 0x1000u) {
        UINT32 phys;
        if (!xlate(c, lin, 1, &phys)) { for (int i = 0; i < 15; i++) ib[i] = 0; ok = FALSE;
                                        g_fetch_valid = 0; g_fetch_badlin = lin; }
        else if (gpa_in_ram(phys, 15u))
            memcpy(ib, guest_pages[phys >> GUEST_PAGE_SHIFT] + (phys & 0xFFFu), 15);   /* RAM — 한 번에 (같은 페이지라 이어진다) */
        else for (int i = 0; i < 15; i++) ib[i] = mem_read8(phys + (UINT32)i);
    } else {
        /* Slow path: the window crosses a page boundary — translate each byte (the
         * two halves may map non-contiguously; a non-present tail zero-fills). */
        for (int i = 0; i < 15; i++) {
            UINT32 phys;
            if (!xlate(c, lin + (UINT32)i, 1, &phys)) {   /* cached-CR walk (no VMREAD) */
                g_fetch_valid = (UINT8)i; g_fetch_badlin = lin + (UINT32)i;
                for (; i < 15; i++) ib[i] = 0;
                ok = FALSE; break;
            }
            ib[i] = mem_read8(phys);
        }
    }

    fetch_garbage_probe(c, off, lin, ib, ok);
}
static void fetch_garbage_probe(const jit_cpu_t *c, UINT64 off, UINT32 lin, const UINT8 *ib, BOOLEAN ok)
{
    (void)c; (void)off; (void)lin; (void)ib; (void)ok;
#if DEBUG_MODE >= 1 && DEBUG_FREEZE
    const vm_seg_t cs = c->seg[VM_SEG_CS];
    /* Garbage-exec probe (root-event detector).  In real/V86-style addressing
     * (segment base == selector<<4), execution in the IVT/BDA (lin < 0x500) or at a
     * run of zero bytes is worth reporting AT THE FIRST occurrence — not 30 min
     * later as a downstream wedge — with the live regs + stack, so the from-chain
     * that jumped/returned there is recoverable (the common root of the PoP/JEMMEX
     * freezes: 0:13 in the IVT, ca00 in a zeroed UMB).
     * ★"worth reporting" is NOT "proof of a derail": a zero run can be a padding
     * sled the guest walks through (Second Reality does).  Which of the two stops
     * the machine is §garbage-freeze-policy below.  One-shot per class; the
     * zero-sled test is gated on a SUCCESSFUL fetch so a #PF zero-fill
     * (ok==FALSE) can't false-fire. */
    if (cs.base == ((UINT64)cs.selector << 4)) {
        BOOLEAN ivt   = (lin < 0x500u);
        BOOLEAN zsled = (ok && !(ib[0]|ib[1]|ib[2]|ib[3]|ib[4]|ib[5]));
        if (ivt || zsled) {
            /* §garbage-freeze-policy — 감지+로그·스택창은 어느 쪽이든 «항상» 남기고,
             * 기계를 세울지(또는 다른 행동)는 TRAP=garbage 가 정한다 (§1.1).
             *
             * ★실측 2026-08-19: Second Reality(JEMMEX V86)는 시작 중에 0 여섯 바이트를
             * **지나간다**.  그 자리 네 바이트 뒤가 진짜 코드(`mov ax,13h; int 10h`)이고,
             * 얼리지 않고 로그만 남기게 하면 탐지 줄은 그대로 뜨면서 데모가 SETUP
             * 메뉴까지 정상으로 간다.  즉 «0 을 실행했다» 는 관측은 옳고 «그러므로
             * 제어흐름이 이탈했다» 는 추론이 틀렸다.  DEBUG_FREEZE 를 기본 켬으로
             * 돌린 ca4fd6a5 이후 이 게스트가 「실행 즉시 사망」한 것이 그 대가였고,
             * 그건 제품 결함이 아니라 진단 도구가 정상 게스트를 죽인 것이다.
             *
             * ★그래서 이제 «기본 얼림» 은 없다 — IVT/BDA(lin<0x500) 실행조차 기본은
             * 로그만이다(옛 「IVT 는 무조건 freeze」·JIT_GARBAGE_FREEZE 삭제).  IVT/0-슬레드
             * 구분은 로그 문구로 남기고, 얼리려면 TRAP=garbage/dump(또는 con/exit)로 무장한다.
             * 값이 있는 것은 «얼리기» 가 아니라 «그 순간의 from-chain»(아래 스택 창)이다. */
            static BOOLEAN fired_ivt, fired_z;
            BOOLEAN *fired = ivt ? &fired_ivt : &fired_z;   /* 한쪽이 다른 쪽을 가리지 않게 */
            if (!*fired) {
                *fired = TRUE;
                serial_printf("[garbage-exec] real/V86 exec at %x:%x (lin=%x) "
                              "bytes=%02x %02x %02x %02x — %a\n",
                              (UINT64)cs.selector, (UINT64)(off & 0xFFFFu), (UINT64)lin,
                              ib[0], ib[1], ib[2], ib[3],
                              ivt ? "IVT/BDA(lin<0x500) exec — 모호 없는 제어흐름 이탈"
                                  : "0-sled — 무해할 수 있음(SR JEMMEX 등)");
                /* Capture the return-chain RIGHT HERE — exact at the garbage point.
                 * The freeze/snapshot can slip post-fault (the jit finishes the
                 * block before bailing), but this stack window shows WHAT jumped/
                 * returned the guest into the garbage = the actual corruptor's trail.
                 * Read from SP-4 (2 just-popped words, incl a near-RET target) up. */
                {
                    vm_seg_t ss = c->seg[VM_SEG_SS];
                    UINT16 sp = (UINT16)(c->gpr[4] & 0xFFFFu);
                    serial_printf("[garbage-exec] SS:SP=%x:%x stack[SP-4..]:",
                                  (UINT64)ss.selector, (UINT64)sp);
                    for (int s = -2; s < 12; s++) {
                        UINT16 w = 0; UINT32 p0, p1;
                        UINT32 wl = (UINT32)(ss.base + (UINT16)(sp + (UINT16)(s * 2)));
                        if (xlate(c, wl, 1, &p0) && xlate(c, wl + 1u, 1, &p1))
                            w = (UINT16)mem_read8(p0) | ((UINT16)mem_read8(p1) << 8);
                        serial_printf(" %x", (UINT64)w);
                    }
                    serial_print("\n");
                }
                /* §1.1 — 감지+로그·스택창은 항상, 행동은 TRAP=garbage 가 정한다.
                 * ★옛 정책(IVT 는 무조건 freeze, 0-슬레드는 JIT_GARBAGE_FREEZE=1 일 때만)
                 *  삭제 — 이제 IVT 도 기본은 로그만, 얼리려면 TRAP=garbage/dump(또는 con/exit). */
                trap_event(TRAP_GARBAGE);
            }
        }
    }
#endif
}

/* 레지스터 자리 읽기/쓰기 — JIT 이 굽는 packed id (LREG_PACK, jit_internal.h): rk·slot·폭. */
BOOLEAN lreg_read_s(jit_cpu_t *c, UINT32 rid, UINT64 *out)
{
    UINT8 rk = LREG_RK(rid), slot = LREG_SLOT(rid);
    switch (rk) {
    case RK_GPR8L: *out =  c->gpr[slot]        & 0xFFu;       return TRUE;
    case RK_GPR8H: *out = (c->gpr[slot] >> 8)  & 0xFFu;       return TRUE;
    case RK_GPR16: *out =  c->gpr[slot]        & 0xFFFFu;     return TRUE;
    case RK_GPR32: *out =  c->gpr[slot]        & 0xFFFFFFFFu; return TRUE;
    case RK_SEG:   *out =  c->seg[slot].selector;             return TRUE;
    default: return FALSE;
    }
}
/* ★`RK_SEG` 는 FALSE 다: 세그먼트 «쓰기» 는 이 길로 오지 않는다 (MOV Sreg·POP Sreg 는 자기
 * 방출기가 있다 — DESIGN-JIT §3.2).  조용히 통과시키면 그게 침묵이다. */
BOOLEAN lreg_write_s(jit_cpu_t *c, UINT32 rid, UINT64 val)
{
    UINT8 rk = LREG_RK(rid), slot = LREG_SLOT(rid);
    switch (rk) {
    case RK_GPR8L: c->gpr[slot] = (c->gpr[slot] & ~0xFFull)   | (val & 0xFFu);          return TRUE;
    case RK_GPR8H: c->gpr[slot] = (c->gpr[slot] & ~0xFF00ull) | ((val & 0xFFu) << 8);   return TRUE;
    case RK_GPR16: c->gpr[slot] = (c->gpr[slot] & ~0xFFFFull) | (val & 0xFFFFu);        return TRUE;
    case RK_GPR32: c->gpr[slot] =  val & 0xFFFFFFFFu;                                      return TRUE;
    default: return FALSE;
    }
}

/* Lowered effective-address OFFSET (intra-segment, address-size wrapped) — the
 * address half of lmem_ea, split out for the multi-part memory operands (LGDT/
 * SGDT's m16&32, BOUND's bounds pair) whose handlers must wrap the offset of the
 * SECOND part by the address size themselves before re-adding the segment base
 * (Bochs: `(eaddr+2) & i->asize_mask()`). */
/* ── 주소 산술은 **필드를 받는다** — 규칙은 core 한 벌, 그릇 판(`_j`)은 어댑터 ──
 *
 * ★인자를 「곱수(`scale`)」로 받는다.  `jit_emit_lea_ea_f` 는 «미는 수»(로그)를
 *   받는데, 그건 그쪽이 **shift 명령을 내기** 때문이다.  여기는 **곱하므로** 곱수를
 *   받는다 — 일관성 규칙이 아니라 «하는 일» 이 표현을 정한다.  (그릇은 로그를
 *   실으므로 그릇 어댑터가 `1 << shift` 로 넘긴다.)
 * ★`disp` 는 **INT64 그대로**다.  32 비트로 좁히면 그것이 새 규약이 되고, 오늘
 *   그것이 성립하는지 안 쟀다.  좁히는 것은 별건이다. */
UINT64 lmem_off_f(jit_cpu_t *c, UINT8 base_slot, UINT8 base_w,
                  UINT8 index_slot, UINT8 index_w, UINT8 scale,
                  INT64 disp, UINT8 addr32)
{
    UINT64 addr = 0;
    if (base_slot != 0xFFu)
        addr += (base_w == 4) ? (c->gpr[base_slot] & 0xFFFFFFFFu)
                              : (c->gpr[base_slot] & 0xFFFFu);
    if (index_slot != 0xFFu) {
        UINT64 iv = (index_w == 4) ? (c->gpr[index_slot] & 0xFFFFFFFFu)
                                   : (c->gpr[index_slot] & 0xFFFFu);
        addr += iv * scale;
    }
    addr += (UINT64)disp;
    return addr & (addr32 ? 0xFFFFFFFFull : 0xFFFFull);
}

