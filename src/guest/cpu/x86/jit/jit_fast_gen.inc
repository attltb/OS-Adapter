/* 시스템 · x87 · SIMD 꼴의 방출 함수 — 특수화(폭 · 피연산자 종류 · 모드 문맥)마다 하나.
 *   바이트를 곧장 내고 자리(REG 자리표시자 · k · 블록 사실 · 접근)는 `jfd_*` 가 그 자리에서 채운다 (jit_fast.inc §fast-gen).
 *   꼴마다 특수화 표(`jfg_<꼴>_<멤버>_tab[]` — 첨자 = `jfg_<꼴>_index`)와 rip 끝 · x87 계약 표가 붙는다. */
/* 방출 함수 몸은 emit/gen.jem (→ build/jem_gen.inc) — 여기는 특수화 표 · 첨자 · rip 끝 · x87 계약 표 */
#include "jem_gen.inc"


/* ── sysreg_smsw ── */
typedef int (*jfg_sysreg_smsw_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_sysreg_smsw_index(UINT8 w, UINT8 k0)
{
    unsigned idx = (w == 2) ? 0u : 1u;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_sysreg_smsw_seg_fn jfg_sysreg_smsw_smsw_tab[] = { jem_jfg_sysreg_smsw_smsw__sp0, jem_jfg_sysreg_smsw_smsw__sp1 };
static const UINT8 jfg_sysreg_smsw_smsw_ripf[] = { 1u, 1u };
static const UINT8 jfg_sysreg_smsw_smsw_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_smsw_smsw_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_sysreg_smsw_smsw_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysreg_smsw_smsw_homes[] = { 1u, 1u };

/* ── sysreg_smsw_m ── */
typedef int (*jfg_sysreg_smsw_m_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_sysreg_smsw_m_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_sysreg_smsw_m_seg_fn jfg_sysreg_smsw_m_smsw_tab[] = { jem_jfg_sysreg_smsw_m_smsw__sp0 };
static const UINT8 jfg_sysreg_smsw_m_smsw_ripf[] = { 1u };
static const UINT8 jfg_sysreg_smsw_m_smsw_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_smsw_m_smsw_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_smsw_m_smsw_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_smsw_m_smsw_homes[] = { 1u };

/* ── sysreg_sgdt ── */
typedef int (*jfg_sysreg_sgdt_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_sysreg_sgdt_index(UINT8 w, UINT8 k0, UINT8 k1)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_sysreg_sgdt_seg_fn jfg_sysreg_sgdt_tab[] = { jem_jfg_sysreg_sgdt__sp0 };
static const UINT8 jfg_sysreg_sgdt_ripf[] = { 1u };
static const UINT8 jfg_sysreg_sgdt_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_sgdt_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_sgdt_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_sgdt_homes[] = { 1u };

/* ── sysreg_sidt ── */
typedef int (*jfg_sysreg_sidt_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static const jfg_sysreg_sidt_seg_fn jfg_sysreg_sidt_tab[] = { jem_jfg_sysreg_sidt__sp0 };
static const UINT8 jfg_sysreg_sidt_ripf[] = { 1u };
static const UINT8 jfg_sysreg_sidt_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_sidt_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_sidt_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_sidt_homes[] = { 1u };

/* ── sysreg_ldt ── */

static inline unsigned jfg_sysreg_ldt_index(UINT8 w, UINT8 k0, UINT8 k1)
{
    unsigned idx = (w == 2) ? 0u : 1u;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const UINT8 jfg_sysreg_ldt_lgdt_ripf[] = { 1u, 1u };
static const UINT8 jfg_sysreg_ldt_lgdt_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_ldt_lgdt_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_sysreg_ldt_lgdt_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysreg_ldt_lgdt_homes[] = { 1u, 1u };
static const UINT8 jfg_sysreg_ldt_lidt_ripf[] = { 1u, 1u };
static const UINT8 jfg_sysreg_ldt_lidt_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_ldt_lidt_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_sysreg_ldt_lidt_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysreg_ldt_lidt_homes[] = { 1u, 1u };

/* ── sysreg_crrd ── */

static inline unsigned jfg_sysreg_crrd_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const UINT8 jfg_sysreg_crrd_movcr0_ripf[] = { 1u };
static const UINT8 jfg_sysreg_crrd_movcr0_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_crrd_movcr0_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_crrd_movcr0_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_crrd_movcr0_homes[] = { 1u };
static const UINT8 jfg_sysreg_crrd_movcr2_ripf[] = { 1u };
static const UINT8 jfg_sysreg_crrd_movcr2_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_crrd_movcr2_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_crrd_movcr2_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_crrd_movcr2_homes[] = { 1u };
static const UINT8 jfg_sysreg_crrd_movcr3_ripf[] = { 1u };
static const UINT8 jfg_sysreg_crrd_movcr3_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_crrd_movcr3_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_crrd_movcr3_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_crrd_movcr3_homes[] = { 1u };
static const UINT8 jfg_sysreg_crrd_movcr4_ripf[] = { 1u };
static const UINT8 jfg_sysreg_crrd_movcr4_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_crrd_movcr4_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_crrd_movcr4_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_crrd_movcr4_homes[] = { 1u };

/* ── sysreg_crwr ── */

static inline unsigned jfg_sysreg_crwr_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const UINT8 jfg_sysreg_crwr_movcr0_ripf[] = { 1u };
static const UINT8 jfg_sysreg_crwr_movcr0_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_crwr_movcr0_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_crwr_movcr0_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_crwr_movcr0_homes[] = { 1u };
static const UINT8 jfg_sysreg_crwr_movcr2_ripf[] = { 1u };
static const UINT8 jfg_sysreg_crwr_movcr2_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_crwr_movcr2_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_crwr_movcr2_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_crwr_movcr2_homes[] = { 1u };
static const UINT8 jfg_sysreg_crwr_movcr3_ripf[] = { 1u };
static const UINT8 jfg_sysreg_crwr_movcr3_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_crwr_movcr3_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_crwr_movcr3_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_crwr_movcr3_homes[] = { 1u };
static const UINT8 jfg_sysreg_crwr_movcr4_ripf[] = { 1u };
static const UINT8 jfg_sysreg_crwr_movcr4_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_crwr_movcr4_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_crwr_movcr4_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_crwr_movcr4_homes[] = { 1u };

/* ── sysreg_lmsw ── */

static inline unsigned jfg_sysreg_lmsw_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 2u + (unsigned)(((k0 == LOP_MEM) ? 1 : 0));
    return idx;
}
static const UINT8 jfg_sysreg_lmsw_lmsw_ripf[] = { 1u, 1u };
static const UINT8 jfg_sysreg_lmsw_lmsw_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_lmsw_lmsw_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_sysreg_lmsw_lmsw_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysreg_lmsw_lmsw_homes[] = { 1u, 1u };

/* ── sysreg_invlpg ── */

static inline unsigned jfg_sysreg_invlpg_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const UINT8 jfg_sysreg_invlpg_invlpg_ripf[] = { 1u };
static const UINT8 jfg_sysreg_invlpg_invlpg_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_invlpg_invlpg_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_invlpg_invlpg_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_invlpg_invlpg_homes[] = { 1u };

/* ── sysreg_drrd ── */

static const UINT8 jfg_sysreg_drrd_movdr0_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr0_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drrd_movdr0_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drrd_movdr0_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drrd_movdr0_homes[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr1_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr1_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drrd_movdr1_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drrd_movdr1_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drrd_movdr1_homes[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr2_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr2_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drrd_movdr2_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drrd_movdr2_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drrd_movdr2_homes[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr3_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr3_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drrd_movdr3_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drrd_movdr3_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drrd_movdr3_homes[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr4_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr4_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drrd_movdr4_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drrd_movdr4_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drrd_movdr4_homes[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr5_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr5_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drrd_movdr5_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drrd_movdr5_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drrd_movdr5_homes[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr6_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr6_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drrd_movdr6_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drrd_movdr6_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drrd_movdr6_homes[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr7_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drrd_movdr7_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drrd_movdr7_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drrd_movdr7_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drrd_movdr7_homes[] = { 1u };

/* ── sysreg_drwr ── */

static const UINT8 jfg_sysreg_drwr_movdr0_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr0_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drwr_movdr0_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drwr_movdr0_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drwr_movdr0_homes[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr1_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr1_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drwr_movdr1_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drwr_movdr1_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drwr_movdr1_homes[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr2_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr2_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drwr_movdr2_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drwr_movdr2_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drwr_movdr2_homes[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr3_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr3_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drwr_movdr3_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drwr_movdr3_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drwr_movdr3_homes[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr4_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr4_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drwr_movdr4_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drwr_movdr4_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drwr_movdr4_homes[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr5_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr5_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drwr_movdr5_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drwr_movdr5_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drwr_movdr5_homes[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr6_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr6_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drwr_movdr6_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drwr_movdr6_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drwr_movdr6_homes[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr7_ripf[] = { 1u };
static const UINT8 jfg_sysreg_drwr_movdr7_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_drwr_movdr7_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_drwr_movdr7_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_drwr_movdr7_homes[] = { 1u };

/* ── sysreg_sxdt ── */

static inline unsigned jfg_sysreg_sxdt_index(UINT8 w, UINT8 k0)
{
    unsigned idx = (w == 2) ? 0u : 1u;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const UINT8 jfg_sysreg_sxdt_sldt_ripf[] = { 1u, 1u };
static const UINT8 jfg_sysreg_sxdt_sldt_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_sxdt_sldt_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_sysreg_sxdt_sldt_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysreg_sxdt_sldt_homes[] = { 1u, 1u };
static const UINT8 jfg_sysreg_sxdt_str_ripf[] = { 1u, 1u };
static const UINT8 jfg_sysreg_sxdt_str_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_sxdt_str_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_sysreg_sxdt_str_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysreg_sxdt_str_homes[] = { 1u, 1u };

/* ── sysreg_sxdt_m ── */

static inline unsigned jfg_sysreg_sxdt_m_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const UINT8 jfg_sysreg_sxdt_m_sldt_ripf[] = { 1u };
static const UINT8 jfg_sysreg_sxdt_m_sldt_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_sxdt_m_sldt_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_sxdt_m_sldt_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_sxdt_m_sldt_homes[] = { 1u };
static const UINT8 jfg_sysreg_sxdt_m_str_ripf[] = { 1u };
static const UINT8 jfg_sysreg_sxdt_m_str_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_sysreg_sxdt_m_str_fp_trap[] = { 0u };
static const UINT8 jfg_sysreg_sxdt_m_str_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_sysreg_sxdt_m_str_homes[] = { 1u };

/* ── sysdesc_lxdt ── */

static inline unsigned jfg_sysdesc_lxdt_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 2u + (unsigned)(((k0 == LOP_MEM) ? 1 : 0));
    return idx;
}
static const UINT8 jfg_sysdesc_lxdt_lldt_ripf[] = { 1u, 1u };
static const UINT8 jfg_sysdesc_lxdt_lldt_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysdesc_lxdt_lldt_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_sysdesc_lxdt_lldt_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysdesc_lxdt_lldt_homes[] = { 1u, 1u };
static const UINT8 jfg_sysdesc_lxdt_ltr_ripf[] = { 1u, 1u };
static const UINT8 jfg_sysdesc_lxdt_ltr_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysdesc_lxdt_ltr_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_sysdesc_lxdt_ltr_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysdesc_lxdt_ltr_homes[] = { 1u, 1u };

/* ── sysdesc_sq ── */

static inline unsigned jfg_sysdesc_sq_index(UINT8 w, UINT8 k0, UINT8 k1)
{
    unsigned idx = (w == 2) ? 0u : 1u;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 2u + (unsigned)(((k1 == LOP_MEM) ? 1 : 0));
    return idx;
}
static const UINT8 jfg_sysdesc_sq_lar_ripf[] = { 1u, 1u, 1u, 1u };
static const UINT8 jfg_sysdesc_sq_lar_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP, JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysdesc_sq_lar_fp_trap[] = { 0u, 0u, 0u, 0u };
static const UINT8 jfg_sysdesc_sq_lar_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY, JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysdesc_sq_lar_homes[] = { 1u, 1u, 1u, 1u };
static const UINT8 jfg_sysdesc_sq_lsl_ripf[] = { 1u, 1u, 1u, 1u };
static const UINT8 jfg_sysdesc_sq_lsl_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP, JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysdesc_sq_lsl_fp_trap[] = { 0u, 0u, 0u, 0u };
static const UINT8 jfg_sysdesc_sq_lsl_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY, JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysdesc_sq_lsl_homes[] = { 1u, 1u, 1u, 1u };

/* ── sysdesc_sq_s ── */

static inline unsigned jfg_sysdesc_sq_s_index(UINT8 w, UINT8 k0, UINT8 k1)
{
    unsigned idx = (w == 2) ? 0u : 1u;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 2u + (unsigned)(((k1 == LOP_MEM) ? 1 : 0));
    return idx;
}
static const UINT8 jfg_sysdesc_sq_s_lar_ripf[] = { 1u, 1u, 1u, 1u };
static const UINT8 jfg_sysdesc_sq_s_lar_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP, JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysdesc_sq_s_lar_fp_trap[] = { 0u, 0u, 0u, 0u };
static const UINT8 jfg_sysdesc_sq_s_lar_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY, JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysdesc_sq_s_lar_homes[] = { 1u, 1u, 1u, 1u };
static const UINT8 jfg_sysdesc_sq_s_lsl_ripf[] = { 1u, 1u, 1u, 1u };
static const UINT8 jfg_sysdesc_sq_s_lsl_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP, JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysdesc_sq_s_lsl_fp_trap[] = { 0u, 0u, 0u, 0u };
static const UINT8 jfg_sysdesc_sq_s_lsl_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY, JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysdesc_sq_s_lsl_homes[] = { 1u, 1u, 1u, 1u };

/* ── sysdesc_ver ── */

static inline unsigned jfg_sysdesc_ver_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 2u + (unsigned)(((k0 == LOP_MEM) ? 1 : 0));
    return idx;
}
static const UINT8 jfg_sysdesc_ver_verr_ripf[] = { 1u, 1u };
static const UINT8 jfg_sysdesc_ver_verr_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysdesc_ver_verr_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_sysdesc_ver_verr_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysdesc_ver_verr_homes[] = { 1u, 1u };
static const UINT8 jfg_sysdesc_ver_verw_ripf[] = { 1u, 1u };
static const UINT8 jfg_sysdesc_ver_verw_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_sysdesc_ver_verw_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_sysdesc_ver_verw_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_sysdesc_ver_verw_homes[] = { 1u, 1u };

/* ── bound ── */
typedef int (*jfg_bound_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_bound_index(UINT8 w, UINT8 k0, UINT8 k1)
{
    unsigned idx = (w == 2) ? 0u : 1u;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_bound_seg_fn jfg_bound_tab[] = { jem_jfg_bound__sp0, jem_jfg_bound__sp1 };
static const UINT8 jfg_bound_ripf[] = { 1u, 1u };
static const UINT8 jfg_bound_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_bound_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_bound_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_bound_homes[] = { 1u, 1u };

/* ── flow_rsm ── */
typedef int (*jfg_flow_rsm_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32);

static inline unsigned jfg_flow_rsm_index(UINT8 w, UINT8 k0, BOOLEAN src_imm)
{
    unsigned idx = (w == 2) ? 0u : 1u;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_flow_rsm_seg_fn jfg_flow_rsm_rsm_tab[] = { jem_jfg_flow_rsm_rsm__sp0, jem_jfg_flow_rsm_rsm__sp1 };
static const UINT8 jfg_flow_rsm_rsm_ripf[] = { 2u, 2u };
static const UINT8 jfg_flow_rsm_rsm_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_flow_rsm_rsm_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_flow_rsm_rsm_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_flow_rsm_rsm_homes[] = { 1u, 1u };

/* ── flow_ud ── */
typedef int (*jfg_flow_ud_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_flow_ud_index(UINT8 w)
{
    unsigned idx = 0u; (void)w;
    return idx;
}
static const jfg_flow_ud_seg_fn jfg_flow_ud_tab[] = { jem_jfg_flow_ud__sp0 };
static const UINT8 jfg_flow_ud_ripf[] = { 0u };
static const UINT8 jfg_flow_ud_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_flow_ud_fp_trap[] = { 0u };
static const UINT8 jfg_flow_ud_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_flow_ud_homes[] = { 1u };

/* ── hlt ── */

static inline unsigned jfg_hlt_index(UINT8 w)
{
    unsigned idx = 0u; (void)w;
    return idx;
}
static const UINT8 jfg_hlt_ripf[] = { 2u };
static const UINT8 jfg_hlt_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_hlt_fp_trap[] = { 0u };
static const UINT8 jfg_hlt_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_hlt_homes[] = { 1u };

/* ── flow_retf ── */
typedef int (*jfg_flow_retf_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32);

static inline unsigned jfg_flow_retf_index(UINT8 w, UINT8 k0, BOOLEAN src_imm)
{
    unsigned idx = (w == 2) ? 0u : 1u;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_flow_retf_seg_fn jfg_flow_retf_retf_tab[] = { jem_jfg_flow_retf_retf__sp0, jem_jfg_flow_retf_retf__sp1 };
static const UINT8 jfg_flow_retf_retf_ripf[] = { 2u, 2u };
static const UINT8 jfg_flow_retf_retf_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_flow_retf_retf_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_flow_retf_retf_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_flow_retf_retf_homes[] = { 1u, 1u };

/* ── flow_fard ── */
typedef int (*jfg_flow_fard_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32);

static inline unsigned jfg_flow_fard_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = (w == 2) ? 0u : 1u;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_flow_fard_seg_fn jfg_flow_fard_callf_tab[] = { jem_jfg_flow_fard_callf__sp0, jem_jfg_flow_fard_callf__sp1 };
static const UINT8 jfg_flow_fard_callf_ripf[] = { 2u, 2u };
static const UINT8 jfg_flow_fard_callf_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_flow_fard_callf_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_flow_fard_callf_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_flow_fard_callf_homes[] = { 1u, 1u };
static const jfg_flow_fard_seg_fn jfg_flow_fard_jmpf_tab[] = { jem_jfg_flow_fard_jmpf__sp0, jem_jfg_flow_fard_jmpf__sp1 };
static const UINT8 jfg_flow_fard_jmpf_ripf[] = { 2u, 2u };
static const UINT8 jfg_flow_fard_jmpf_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_flow_fard_jmpf_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_flow_fard_jmpf_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_flow_fard_jmpf_homes[] = { 1u, 1u };

/* ── flow_fari ── */
typedef int (*jfg_flow_fari_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32);

static inline unsigned jfg_flow_fari_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = (w == 2) ? 0u : 1u;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_flow_fari_seg_fn jfg_flow_fari_callf_tab[] = { jem_jfg_flow_fari_callf__sp0, jem_jfg_flow_fari_callf__sp1 };
static const UINT8 jfg_flow_fari_callf_ripf[] = { 2u, 2u };
static const UINT8 jfg_flow_fari_callf_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_flow_fari_callf_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_flow_fari_callf_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_flow_fari_callf_homes[] = { 1u, 1u };
static const jfg_flow_fari_seg_fn jfg_flow_fari_jmpf_tab[] = { jem_jfg_flow_fari_jmpf__sp0, jem_jfg_flow_fari_jmpf__sp1 };
static const UINT8 jfg_flow_fari_jmpf_ripf[] = { 2u, 2u };
static const UINT8 jfg_flow_fari_jmpf_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_flow_fari_jmpf_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_flow_fari_jmpf_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_flow_fari_jmpf_homes[] = { 1u, 1u };

/* ── cmpxchg8b ── */
typedef int (*jfg_cmpxchg8b_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_cmpxchg8b_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_cmpxchg8b_seg_fn jfg_cmpxchg8b_tab[] = { jem_jfg_cmpxchg8b__sp0 };
static const UINT8 jfg_cmpxchg8b_ripf[] = { 1u };
static const UINT8 jfg_cmpxchg8b_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_cmpxchg8b_fp_trap[] = { 0u };
static const UINT8 jfg_cmpxchg8b_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_cmpxchg8b_homes[] = { 1u };

/* ── x87ctl_st ── */
typedef int (*jfg_x87ctl_st_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_x87ctl_st_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 2u + (unsigned)(((k0 == LOP_MEM) ? 1 : 0));
    return idx;
}
static const jfg_x87ctl_st_seg_fn jfg_x87ctl_st_fnstcw_tab[] = { jem_jfg_x87ctl_st_fnstcw__sp0, jem_jfg_x87ctl_st_fnstcw__sp1 };
static const UINT8 jfg_x87ctl_st_fnstcw_ripf[] = { 1u, 1u };
static const UINT8 jfg_x87ctl_st_fnstcw_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_st_fnstcw_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_x87ctl_st_fnstcw_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_st_fnstcw_homes[] = { 1u, 1u };
static const jfg_x87ctl_st_seg_fn jfg_x87ctl_st_fnstsw_tab[] = { jem_jfg_x87ctl_st_fnstsw__sp0, jem_jfg_x87ctl_st_fnstsw__sp1 };
static const UINT8 jfg_x87ctl_st_fnstsw_ripf[] = { 1u, 1u };
static const UINT8 jfg_x87ctl_st_fnstsw_fp_eff[] = { JLINK_FPE_KEEP, JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_st_fnstsw_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_x87ctl_st_fnstsw_fp_req[] = { JLINK_FP_ANY, JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_st_fnstsw_homes[] = { 1u, 1u };
static const jfg_x87ctl_st_seg_fn jfg_x87ctl_st_fnstcw_n_tab[] = { jem_jfg_x87ctl_st_fnstcw_n__sp0, jem_jfg_x87ctl_st_fnstcw_n__sp1 };
static const UINT8 jfg_x87ctl_st_fnstcw_n_ripf[] = { 1u, 1u };
static const UINT8 jfg_x87ctl_st_fnstcw_n_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_x87ctl_st_fnstcw_n_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_x87ctl_st_fnstcw_n_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_x87ctl_st_fnstcw_n_homes[] = { 1u, 1u };
static const jfg_x87ctl_st_seg_fn jfg_x87ctl_st_fnstsw_n_tab[] = { jem_jfg_x87ctl_st_fnstsw_n__sp0, jem_jfg_x87ctl_st_fnstsw_n__sp1 };
static const UINT8 jfg_x87ctl_st_fnstsw_n_ripf[] = { 1u, 1u };
static const UINT8 jfg_x87ctl_st_fnstsw_n_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_x87ctl_st_fnstsw_n_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_x87ctl_st_fnstsw_n_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_x87ctl_st_fnstsw_n_homes[] = { 1u, 1u };

/* ── x87ctl_env ── */
typedef int (*jfg_x87ctl_env_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_x87ctl_env_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_x87ctl_env_seg_fn jfg_x87ctl_env_x87env_tab[] = { jem_jfg_x87ctl_env_x87env__sp0 };
static const UINT8 jfg_x87ctl_env_x87env_ripf[] = { 1u };
static const UINT8 jfg_x87ctl_env_x87env_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_env_x87env_fp_trap[] = { 0u };
static const UINT8 jfg_x87ctl_env_x87env_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_env_x87env_homes[] = { 2u };

/* ── x87ctl_ld ── */
typedef int (*jfg_x87ctl_ld_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_x87ctl_ld_index(UINT8 w, UINT8 k0)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_x87ctl_ld_seg_fn jfg_x87ctl_ld_fldcw_tab[] = { jem_jfg_x87ctl_ld_fldcw__sp0 };
static const UINT8 jfg_x87ctl_ld_fldcw_ripf[] = { 1u };
static const UINT8 jfg_x87ctl_ld_fldcw_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_ld_fldcw_fp_trap[] = { 0u };
static const UINT8 jfg_x87ctl_ld_fldcw_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_ld_fldcw_homes[] = { 1u };
static const jfg_x87ctl_ld_seg_fn jfg_x87ctl_ld_fldcw_n_tab[] = { jem_jfg_x87ctl_ld_fldcw_n__sp0 };
static const UINT8 jfg_x87ctl_ld_fldcw_n_ripf[] = { 1u };
static const UINT8 jfg_x87ctl_ld_fldcw_n_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_x87ctl_ld_fldcw_n_fp_trap[] = { 1u };
static const UINT8 jfg_x87ctl_ld_fldcw_n_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_x87ctl_ld_fldcw_n_homes[] = { 1u };

/* ── x87ctl_nul ── */
typedef int (*jfg_x87ctl_nul_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_x87ctl_nul_index(UINT8 w)
{
    unsigned idx = 0u; (void)w;
    return idx;
}
static const jfg_x87ctl_nul_seg_fn jfg_x87ctl_nul_fnclex_tab[] = { jem_jfg_x87ctl_nul_fnclex__sp0 };
static const UINT8 jfg_x87ctl_nul_fnclex_ripf[] = { 1u };
static const UINT8 jfg_x87ctl_nul_fnclex_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_nul_fnclex_fp_trap[] = { 0u };
static const UINT8 jfg_x87ctl_nul_fnclex_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_nul_fnclex_homes[] = { 1u };
static const jfg_x87ctl_nul_seg_fn jfg_x87ctl_nul_fwait_tab[] = { jem_jfg_x87ctl_nul_fwait__sp0 };
static const UINT8 jfg_x87ctl_nul_fwait_ripf[] = { 1u };
static const UINT8 jfg_x87ctl_nul_fwait_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_nul_fwait_fp_trap[] = { 0u };
static const UINT8 jfg_x87ctl_nul_fwait_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_nul_fwait_homes[] = { 1u };
static const jfg_x87ctl_nul_seg_fn jfg_x87ctl_nul_fninit_tab[] = { jem_jfg_x87ctl_nul_fninit__sp0 };
static const UINT8 jfg_x87ctl_nul_fninit_ripf[] = { 1u };
static const UINT8 jfg_x87ctl_nul_fninit_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_nul_fninit_fp_trap[] = { 0u };
static const UINT8 jfg_x87ctl_nul_fninit_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_nul_fninit_homes[] = { 1u };
static const jfg_x87ctl_nul_seg_fn jfg_x87ctl_nul_fsetpm_tab[] = { jem_jfg_x87ctl_nul_fsetpm__sp0 };
static const UINT8 jfg_x87ctl_nul_fsetpm_ripf[] = { 1u };
static const UINT8 jfg_x87ctl_nul_fsetpm_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_nul_fsetpm_fp_trap[] = { 0u };
static const UINT8 jfg_x87ctl_nul_fsetpm_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_nul_fsetpm_homes[] = { 1u };
static const jfg_x87ctl_nul_seg_fn jfg_x87ctl_nul_feni_tab[] = { jem_jfg_x87ctl_nul_feni__sp0 };
static const UINT8 jfg_x87ctl_nul_feni_ripf[] = { 1u };
static const UINT8 jfg_x87ctl_nul_feni_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_nul_feni_fp_trap[] = { 0u };
static const UINT8 jfg_x87ctl_nul_feni_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_nul_feni_homes[] = { 1u };
static const jfg_x87ctl_nul_seg_fn jfg_x87ctl_nul_fdisi_tab[] = { jem_jfg_x87ctl_nul_fdisi__sp0 };
static const UINT8 jfg_x87ctl_nul_fdisi_ripf[] = { 1u };
static const UINT8 jfg_x87ctl_nul_fdisi_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_nul_fdisi_fp_trap[] = { 0u };
static const UINT8 jfg_x87ctl_nul_fdisi_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_nul_fdisi_homes[] = { 1u };

/* ── x87ctl_fxsr ── */
typedef int (*jfg_x87ctl_fxsr_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_x87ctl_fxsr_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_x87ctl_fxsr_seg_fn jfg_x87ctl_fxsr_fxsr_tab[] = { jem_jfg_x87ctl_fxsr_fxsr__sp0 };
static const UINT8 jfg_x87ctl_fxsr_fxsr_ripf[] = { 1u };
static const UINT8 jfg_x87ctl_fxsr_fxsr_fp_eff[] = { JLINK_FPE_KEEP };
static const UINT8 jfg_x87ctl_fxsr_fxsr_fp_trap[] = { 0u };
static const UINT8 jfg_x87ctl_fxsr_fxsr_fp_req[] = { JLINK_FP_ANY };
static const UINT8 jfg_x87ctl_fxsr_fxsr_homes[] = { 2u };

/* ── x87r ── */
typedef int (*jfg_x87r_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_x87r_index(UINT8 w, UINT8 k0, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_x87r_seg_fn jfg_x87r_tab[] = { jem_jfg_x87r__sp0 };
static const UINT8 jfg_x87r_ripf[] = { 1u };
static const UINT8 jfg_x87r_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_x87r_fp_trap[] = { 1u };
static const UINT8 jfg_x87r_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_x87r_homes[] = { 1u };

/* ── x87cc ── */
typedef int (*jfg_x87cc_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_x87cc_index(UINT8 w, UINT8 k0, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_x87cc_seg_fn jfg_x87cc_tab[] = { jem_jfg_x87cc__sp0 };
static const UINT8 jfg_x87cc_ripf[] = { 1u };
static const UINT8 jfg_x87cc_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_x87cc_fp_trap[] = { 1u };
static const UINT8 jfg_x87cc_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_x87cc_homes[] = { 1u };

/* ── x87cmp ── */
typedef int (*jfg_x87cmp_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_x87cmp_index(UINT8 w, UINT8 k0, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_x87cmp_seg_fn jfg_x87cmp_tab[] = { jem_jfg_x87cmp__sp0 };
static const UINT8 jfg_x87cmp_ripf[] = { 1u };
static const UINT8 jfg_x87cmp_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_x87cmp_fp_trap[] = { 1u };
static const UINT8 jfg_x87cmp_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_x87cmp_homes[] = { 1u };

/* ── x87m ── */
typedef int (*jfg_x87m_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_x87m_index(UINT8 w, UINT8 k0, UINT8 k1, UINT8 k2, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_x87m_seg_fn jfg_x87m_tab[] = { jem_jfg_x87m__sp0 };
static const UINT8 jfg_x87m_ripf[] = { 1u };
static const UINT8 jfg_x87m_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_x87m_fp_trap[] = { 1u };
static const UINT8 jfg_x87m_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_x87m_homes[] = { 1u };

/* ── simdg_in ── */
typedef int (*jfg_simdg_in_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_simdg_in_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 2u + (unsigned)(((k0 == LOP_MEM) ? 1 : 0));
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdg_in_seg_fn jfg_simdg_in_simdgi_tab[] = { jem_jfg_simdg_in_simdgi__sp0, jem_jfg_simdg_in_simdgi__sp1 };
static const UINT8 jfg_simdg_in_simdgi_ripf[] = { 1u, 1u };
static const UINT8 jfg_simdg_in_simdgi_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simdg_in_simdgi_fp_trap[] = { 1u, 0u };   /* §movd-res — 레지스터 꼴은 실리콘 트랩 자리 */
static const UINT8 jfg_simdg_in_simdgi_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simdg_in_simdgi_homes[] = { 1u, 1u };

/* ── simdg_in16 ── */
typedef int (*jfg_simdg_in16_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_simdg_in16_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 2u + (unsigned)(((k0 == LOP_MEM) ? 1 : 0));
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdg_in16_seg_fn jfg_simdg_in16_simdgi_tab[] = { jem_jfg_simdg_in16_simdgi__sp0, jem_jfg_simdg_in16_simdgi__sp1 };
static const UINT8 jfg_simdg_in16_simdgi_ripf[] = { 1u, 1u };
static const UINT8 jfg_simdg_in16_simdgi_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simdg_in16_simdgi_fp_trap[] = { 0u, 0u };
static const UINT8 jfg_simdg_in16_simdgi_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simdg_in16_simdgi_homes[] = { 1u, 1u };

/* ── simdg_out4 ── */
typedef int (*jfg_simdg_out4_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_simdg_out4_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdg_out4_seg_fn jfg_simdg_out4_simdgo_tab[] = { jem_jfg_simdg_out4_simdgo__sp0 };
static const UINT8 jfg_simdg_out4_simdgo_ripf[] = { 1u };
static const UINT8 jfg_simdg_out4_simdgo_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_simdg_out4_simdgo_fp_trap[] = { 0u };
static const UINT8 jfg_simdg_out4_simdgo_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_simdg_out4_simdgo_homes[] = { 1u };

/* ── simdg_out ── */
typedef int (*jfg_simdg_out_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);

static inline unsigned jfg_simdg_out_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 2u + (unsigned)(((k0 == LOP_MEM) ? 1 : 0));
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdg_out_seg_fn jfg_simdg_out_simdgo_tab[] = { jem_jfg_simdg_out_simdgo__sp0, jem_jfg_simdg_out_simdgo__sp1 };
static const UINT8 jfg_simdg_out_simdgo_ripf[] = { 1u, 1u };
static const UINT8 jfg_simdg_out_simdgo_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simdg_out_simdgo_fp_trap[] = { 1u, 0u };   /* §movd-res */
static const UINT8 jfg_simdg_out_simdgo_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simdg_out_simdgo_homes[] = { 1u, 1u };

/* ── simdr_2 ── */
typedef int (*jfg_simdr_2_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simdr_2_index(UINT8 w, UINT8 k0, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdr_2_seg_fn jfg_simdr_2_tab[] = { jem_jfg_simdr_2__sp0 };
static const UINT8 jfg_simdr_2_ripf[] = { 1u };
static const UINT8 jfg_simdr_2_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_simdr_2_fp_trap[] = { 1u };
static const UINT8 jfg_simdr_2_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_simdr_2_homes[] = { 1u };

/* ── simd_pi ── */
typedef int (*jfg_simd_pi_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simd_pi_index(UINT8 w, UINT8 k0, UINT8 k1, UINT8 k2, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simd_pi_seg_fn jfg_simd_pi_tab[] = { jem_jfg_simd_pi__sp0, jem_jfg_simd_pi__sp1 };   /* sp1 = §sse-fast */
static const UINT8 jfg_simd_pi_ripf[] = { 1u, 1u };
static const UINT8 jfg_simd_pi_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simd_pi_fp_trap[] = { 1u, 1u };
static const UINT8 jfg_simd_pi_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simd_pi_homes[] = { 2u, 1u };   /* sp1 = §sse-mem (잔류) */

/* ── simd_si ── */
typedef int (*jfg_simd_si_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simd_si_index(UINT8 w, UINT8 k0, UINT8 k1, UINT8 k2, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simd_si_seg_fn jfg_simd_si_tab[] = { jem_jfg_simd_si__sp0, jem_jfg_simd_si__sp1 };   /* sp1 = §sse-fast */
static const UINT8 jfg_simd_si_ripf[] = { 1u, 1u };
static const UINT8 jfg_simd_si_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simd_si_fp_trap[] = { 1u, 1u };
static const UINT8 jfg_simd_si_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simd_si_homes[] = { 2u, 1u };   /* sp1 = §sse-mem (잔류) */

/* ── simd_ni ── */
typedef int (*jfg_simd_ni_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simd_ni_index(UINT8 w, UINT8 k0, UINT8 k1, UINT8 k2, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simd_ni_seg_fn jfg_simd_ni_tab[] = { jem_jfg_simd_ni__sp0 };
static const UINT8 jfg_simd_ni_ripf[] = { 1u };
static const UINT8 jfg_simd_ni_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_simd_ni_fp_trap[] = { 1u };
static const UINT8 jfg_simd_ni_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_simd_ni_homes[] = { 1u };

/* ── simd_p ── */
typedef int (*jfg_simd_p_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simd_p_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simd_p_seg_fn jfg_simd_p_tab[] = { jem_jfg_simd_p__sp0, jem_jfg_simd_p__sp1 };   /* sp1 = §sse-fast */
static const UINT8 jfg_simd_p_ripf[] = { 1u, 1u };
static const UINT8 jfg_simd_p_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simd_p_fp_trap[] = { 1u, 1u };
static const UINT8 jfg_simd_p_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simd_p_homes[] = { 2u, 1u };   /* sp1 = §sse-mem (잔류) */

/* ── simd_s ── */
typedef int (*jfg_simd_s_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simd_s_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simd_s_seg_fn jfg_simd_s_tab[] = { jem_jfg_simd_s__sp0, jem_jfg_simd_s__sp1 };   /* sp1 = §sse-fast */
static const UINT8 jfg_simd_s_ripf[] = { 1u, 1u };
static const UINT8 jfg_simd_s_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simd_s_fp_trap[] = { 1u, 1u };
static const UINT8 jfg_simd_s_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simd_s_homes[] = { 2u, 1u };   /* sp1 = §sse-mem (잔류) */

/* ── simdxg (§c2-gpr · §c2-flags — 손으로: gen.jem jfg_simdxg) ── */
typedef int (*jfg_simdxg_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static const jfg_simdxg_seg_fn jfg_simdxg_tab[] = { jem_jfg_simdxg__sp0, jem_jfg_simdxg__sp1, jem_jfg_simdxg__sp2, jem_jfg_simdxg__sp3, jem_jfg_simdxg__sp4,
                                                     jem_jfg_simdxg__sp5, jem_jfg_simdxg__sp6, jem_jfg_simdxg__sp7, jem_jfg_simdxg__sp8, jem_jfg_simdxg__sp9 };
static const UINT8 jfg_simdxg_ripf[]    = { 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u };
static const UINT8 jfg_simdxg_fp_eff[]  = { JLINK_FPE_LIVE, JLINK_FPE_LIVE, JLINK_FPE_LIVE, JLINK_FPE_LIVE, JLINK_FPE_LIVE,
                                            JLINK_FPE_LIVE, JLINK_FPE_LIVE, JLINK_FPE_LIVE, JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simdxg_fp_trap[] = { 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u };
static const UINT8 jfg_simdxg_fp_req[]  = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT, JLINK_FP_RESIDENT, JLINK_FP_RESIDENT, JLINK_FP_RESIDENT,
                                            JLINK_FP_RESIDENT, JLINK_FP_RESIDENT, JLINK_FP_RESIDENT, JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simdxg_homes[]   = { 2u, 2u, 2u, 2u, 2u, 2u, 2u, 2u, 2u, 2u };

/* ── simd_n ── */
typedef int (*jfg_simd_n_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simd_n_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simd_n_seg_fn jfg_simd_n_tab[] = { jem_jfg_simd_n__sp0 };
static const UINT8 jfg_simd_n_ripf[] = { 1u };
static const UINT8 jfg_simd_n_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_simd_n_fp_trap[] = { 1u };
static const UINT8 jfg_simd_n_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_simd_n_homes[] = { 1u };

/* ── simdr_pi ── */
typedef int (*jfg_simdr_pi_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simdr_pi_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdr_pi_seg_fn jfg_simdr_pi_tab[] = { jem_jfg_simdr_pi__sp0, jem_jfg_simdr_pi__sp1 };   /* sp1 = §sse-fast */
static const UINT8 jfg_simdr_pi_ripf[] = { 1u, 1u };
static const UINT8 jfg_simdr_pi_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simdr_pi_fp_trap[] = { 1u, 1u };
static const UINT8 jfg_simdr_pi_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simdr_pi_homes[] = { 2u, 1u };

/* ── simdr_si ── */
typedef int (*jfg_simdr_si_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simdr_si_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdr_si_seg_fn jfg_simdr_si_tab[] = { jem_jfg_simdr_si__sp0, jem_jfg_simdr_si__sp1 };   /* sp1 = §sse-fast */
static const UINT8 jfg_simdr_si_ripf[] = { 1u, 1u };
static const UINT8 jfg_simdr_si_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simdr_si_fp_trap[] = { 1u, 1u };
static const UINT8 jfg_simdr_si_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simdr_si_homes[] = { 2u, 1u };

/* ── simdr_ni ── */
typedef int (*jfg_simdr_ni_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simdr_ni_index(UINT8 w, UINT8 k0, UINT8 k1, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdr_ni_seg_fn jfg_simdr_ni_tab[] = { jem_jfg_simdr_ni__sp0 };
static const UINT8 jfg_simdr_ni_ripf[] = { 1u };
static const UINT8 jfg_simdr_ni_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_simdr_ni_fp_trap[] = { 1u };
static const UINT8 jfg_simdr_ni_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_simdr_ni_homes[] = { 1u };

/* ── simdr_p ── */
typedef int (*jfg_simdr_p_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simdr_p_index(UINT8 w, UINT8 k0, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdr_p_seg_fn jfg_simdr_p_tab[] = { jem_jfg_simdr_p__sp0, jem_jfg_simdr_p__sp1 };   /* sp1 = §sse-fast */
static const UINT8 jfg_simdr_p_ripf[] = { 1u, 1u };
static const UINT8 jfg_simdr_p_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simdr_p_fp_trap[] = { 1u, 1u };
static const UINT8 jfg_simdr_p_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simdr_p_homes[] = { 2u, 1u };

/* ── simdr_s ── */
typedef int (*jfg_simdr_s_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simdr_s_index(UINT8 w, UINT8 k0, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdr_s_seg_fn jfg_simdr_s_tab[] = { jem_jfg_simdr_s__sp0, jem_jfg_simdr_s__sp1 };   /* sp1 = §sse-fast */
static const UINT8 jfg_simdr_s_ripf[] = { 1u, 1u };
static const UINT8 jfg_simdr_s_fp_eff[] = { JLINK_FPE_LIVE, JLINK_FPE_LIVE };
static const UINT8 jfg_simdr_s_fp_trap[] = { 1u, 1u };
static const UINT8 jfg_simdr_s_fp_req[] = { JLINK_FP_RESIDENT, JLINK_FP_RESIDENT };
static const UINT8 jfg_simdr_s_homes[] = { 2u, 1u };

/* ── simdr_n ── */
typedef int (*jfg_simdr_n_seg_fn)(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *, UINT32, UINT8);

static inline unsigned jfg_simdr_n_index(UINT8 w, UINT8 k0, BOOLEAN src_imm)
{
    unsigned idx = 0u; (void)w;
    idx = idx * 1u + (unsigned)(0);
    return idx;
}
static const jfg_simdr_n_seg_fn jfg_simdr_n_tab[] = { jem_jfg_simdr_n__sp0 };
static const UINT8 jfg_simdr_n_ripf[] = { 1u };
static const UINT8 jfg_simdr_n_fp_eff[] = { JLINK_FPE_LIVE };
static const UINT8 jfg_simdr_n_fp_trap[] = { 1u };
static const UINT8 jfg_simdr_n_fp_req[] = { JLINK_FP_RESIDENT };
static const UINT8 jfg_simdr_n_homes[] = { 1u };
#define jfg_sysreg_drrd_movdr0_r_seg (&jem_jfg_sysreg_drrd_movdr0_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drrd_movdr1_r_seg (&jem_jfg_sysreg_drrd_movdr1_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drrd_movdr2_r_seg (&jem_jfg_sysreg_drrd_movdr2_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drrd_movdr3_r_seg (&jem_jfg_sysreg_drrd_movdr3_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drrd_movdr4_r_seg (&jem_jfg_sysreg_drrd_movdr4_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drrd_movdr5_r_seg (&jem_jfg_sysreg_drrd_movdr5_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drrd_movdr6_r_seg (&jem_jfg_sysreg_drrd_movdr6_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drrd_movdr7_r_seg (&jem_jfg_sysreg_drrd_movdr7_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drwr_movdr0_r_seg (&jem_jfg_sysreg_drwr_movdr0_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drwr_movdr1_r_seg (&jem_jfg_sysreg_drwr_movdr1_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drwr_movdr2_r_seg (&jem_jfg_sysreg_drwr_movdr2_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drwr_movdr3_r_seg (&jem_jfg_sysreg_drwr_movdr3_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drwr_movdr4_r_seg (&jem_jfg_sysreg_drwr_movdr4_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drwr_movdr5_r_seg (&jem_jfg_sysreg_drwr_movdr5_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drwr_movdr6_r_seg (&jem_jfg_sysreg_drwr_movdr6_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
#define jfg_sysreg_drwr_movdr7_r_seg (&jem_jfg_sysreg_drwr_movdr7_tab[0])   /* 이름으로 부르는 곳 (jit_fast.inc) */
/* gen.jem 의 `.byte` 줄 · 숫자로 남은 상수 — 값이 바뀌면 그 줄을 고친다 */
_Static_assert((JIT_LET_DISP(0)) == (-128), "gen.jem: JIT_LET_DISP(0)");
_Static_assert((JIT_LET_DISP(1)) == (-120), "gen.jem: JIT_LET_DISP(1)");
_Static_assert((JIT_RIP_DISP) == (64), "gen.jem: JIT_RIP_DISP");
_Static_assert((JIT_RFLAGS_DISP) == (72), "gen.jem: JIT_RFLAGS_DISP");
_Static_assert(((UINT8)offsetof(x87_ptrs_t, fop_raw)) == (6), "gen.jem: (UINT8)offsetof(x87_ptrs_t, fop_raw)");
