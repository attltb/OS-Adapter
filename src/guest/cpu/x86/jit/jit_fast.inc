/* ── ★§fast — 명령 꼴별 방출기 (번역기) ───────────────────────────────────────────────────────────────────────
 *
 * `jit_xlate_fused` 가 부른다: 명령을 디코드하고 그 꼴의 최종 바이트를 곧장 내고 길이를 돌려준다.
 * 0 = 이 블록에 못 낸다 — `g_xs.jf_short` 면 블록이 가득 (번역 고리가 되감고 블록을 끝낸다 · 다음 블록 머리에서 낸다),
 *   아니면 다루지 않는 인코딩 (블록이 끝나고 VM 이 그 명령을 돈다 — 다룬다는 옵코드면 §fast-scream).
 * 바이트를 내는 모양:
 *   · 짧은 꼴 (레지스터 명령 · proc `call` · Jcc) — 꼴별 코드가 바이트를 곧장 쓴다.
 *   · 긴 고정 꼴 (흐름 셸 · CLD/STD/CWD · ENTER · IN/OUT · LOOP · JMP) — 꼴별 방출 함수 `jfe_*` (값은 인자).
 *   · 메모리·스택 접근 — 블록 자리 표 (§blk-acc: jem 생성 방출 함수 표 `jem_blk_*_tab` — emit/mem.jem) · 축 밖이면 접근 글루
 *     (`jit_emit_res_read_mat`/`_write_mat` · `jf_stk_acc` · SS:[EBP] 읽기).
 *   · 시스템 · x87 · SIMD 꼴 — 특수화 방출 함수 (jit_fast_gen.inc · §fast-gen).
 * 레지스터 자리: 게스트 색인 → 집 (`jf_hr`).  REG 자리표시자의 REX 는 0x40|R|B 로 남는다 (집이 RAX..RBX 여도). */

static BOOLEAN g_jf_built;                    /* 꼴 조회 표를 지었다 */
void audio_alarm(UINT32 ms);

static void jf_route_build(void);

/* 게스트 자리 색인 → 호스트 레지스터 번호 (w=1 은 색인 그대로: AL..BL · AH..BH 가 RAX..RBX 의 바이트라 REX 없이 같은 번호) */
static inline UINT8 jf_hr(UINT8 idx, UINT8 w) { return (w == 1u) ? idx : g_jit_reg_home[idx & 7u]; }

/* 블록에 들어가나 — 꼴 몸의 최악(`JF_BODY`) + 구멍 레시피의 최악(`g_insn_bound_hole`) + 명령 풀 (§insn-bound).
 *   안 들어가면 0 · `g_xs.jf_short` (블록 끝).  `recipe` = JF_NOHOLE 이면 구멍 없음. */
#define JF_BODY   32u
#define JF_NOHOLE 0xFFu
static inline BOOLEAN jf_room2(const jit_emit_t *e, UINT8 r1, UINT8 r2)
{
    const UINT32 h = ((r1 == JF_NOHOLE) ? 0u : g_insn_bound_hole[r1]) + ((r2 == JF_NOHOLE) ? 0u : g_insn_bound_hole[r2]);
    if (e->len + JF_BODY + h + JIT_INSN_GLUE <= e->cap) return TRUE;
    g_xs.jf_short = TRUE;
    return FALSE;
}
static inline BOOLEAN jf_room(const jit_emit_t *e, UINT8 recipe) { return jf_room2(e, recipe, JF_NOHOLE); }

/* 즉치 자리 (§imm-patch, `jimp_resolve` 규칙): 구멍 폭 == 디코더 필드 폭이고 폭 2·4 면 자리 · 아니면 이 명령의 자리를 못 믿는다 */
static inline void jf_imm_site(jit_emit_t *e, UINT32 k, UINT32 host_at, UINT8 hole_w, UINT8 field_w, UINT32 guest_at)
{
    if (!e->imp_n || g_imp_bad) return;
    if (hole_w != field_w || hole_w < 2u) { g_imp_bad = 1u; return; }
    jimp_append(e->imp_n, host_at, (UINT16)(g_xlate_cum[k] + guest_at), hole_w);
}


/* 스택 자리 (블록 자리 표 밖) — 팝 읽기 (recipe 3) · 푸시 쓰기 (recipe 4).  proc 굽기의 같은 일은 `jit_emit_stk_acc` (jit_link_host.inc).
 *   푸시의 값은 `from_hr`(RSI 로 옮긴다) · 팝의 값은 `hr` 로.  집이 살아 있어야 한다. */
static int jf_stk_acc(jit_emit_t *e, UINT8 recipe, UINT8 w, UINT8 from_hr, UINT8 hr, UINT32 k, UINT8 fl, BOOLEAN term)
{
    /* PUSH: 쓰기 성공 «뒤» SP 커밋 · POP: 읽기 «뒤» SP 커밋.  ★§sp-undo 기록은 여기가 아니라
     * 레시피 6 이다 — 「SP 커밋 뒤에 폴트할 걸음이 있는」 명령에 한 번 낸다. */
    jea_t J; __builtin_memset(&J, 0, sizeof J);
    J.base = 4u; J.base_w = 4u; J.index = 0xFFu; J.index_w = 0u; J.shift = 0u;
    J.seg = VM_SEG_SS; J.a32 = JEA_A32_STACK; J.w = w; J.add = 0u;
    if (recipe == 4u) {
        J.disp = -(INT32)w;
        /* ★§mat-hole 2 단계 — 스택 쓰기의 창 꼴: FLAT · Z0 에서는 앞 구멍(EA 머리 · 창 꼬리)이 R11 을 안 깬다 → 값을 R11 에 두고 본문 A 를
         *   `mov gs:[rsi], r11` 한 명령으로 — 구간을 덮는 첫 접근이라 폴트 자리가 되고 재시작은 구멍 머리다.  그 밖의 모드는 옛 꼴. */
        BOOLEAN r11ok = JIT_IS_SS32B0(g_xlate_mode);
        /* §mat-hole — 쓰기 재료 접근 헬퍼 (재료 `mov [rsi], r11` · 값은 칸에서 되올린다).  창은 R11 이 앞 구멍을 건너는 판만 (wfa 0 = 창 안 감) */
        {   jlink_material_t m_, t_; const jlink_material_t *o_ = (const jlink_material_t *)0; UINT8 wa_, wl_;
            if (!jl_hand_mat(&m_, &wa_, &wl_, 1u, w, JR_R11)) return 0;
            /* §stub2 — 스텁 판을 «확실히» 탈 때 (`jit_emit_res_write_mat` 안의 같은 물음 — 같은 인자라 같은 답): 값은 R11 로 곧장 —
             *   EA 머리(`lea esi`)는 R11 을 안 깨고, 칸(STRWVAL)은 스텁·폴트 처리기가 스스로 채운다 → 칸 저장·되올리기가 없다. */
            const BOOLEAN stubw = jit_stub_ok(e, &J, k, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), wa_, &m_, &t_, &o_);
            g_stub_pre = stubw ? o_ : (const jlink_material_t *)0;     /* 아래 쓰기 재료 접근 헬퍼가 같은 인자로 다시 묻지 않게 (같은 답) */
            const UINT64 ns0 = jit_stub_wr_sites();
            if (stubw) {
                je_mov_rr64(e, JR_R11, (from_hr != JLINK_NO_HR) ? from_hr : JR_RSI);
                r11ok = TRUE;
            } else {
                if (from_hr != JLINK_NO_HR && from_hr != JR_RSI)
                    je_mov_rr64(e, JR_RSI, from_hr);
                je_store_d(e, JR_RSI, 8, JR_BASE, JIT_STRWVAL_DISP);      /* 값 — 꼬리를 건넌다 (느린 길의 본문 B 가 되읽는다) */
                if (r11ok) je_mov_rr64(e, JR_R11, JR_RSI);
            }
            g_stub_spc_req = TRUE; g_stub_spc_done = FALSE;                  /* §stk-commit — 스텁 판이면 SP 커밋도 스텁이 */
            if (!jit_emit_res_write_mat(e, &J, k, &fl, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), &m_, r11ok ? wa_ : 0u, wl_, term, !stubw, FALSE))
                { g_stub_spc_req = FALSE; g_stub_pre = (const jlink_material_t *)0; g_jlink_place_why = "jit_link_access:635"; return 0; }
            g_stub_spc_req = FALSE; g_stub_pre = (const jlink_material_t *)0;
            if (stubw && jit_stub_wr_sites() == ns0)
                jit_strict_die("§stub2", "스택 쓰기가 스텁 판이라 물었는데 인라인으로 나갔다 — 칸(STRWVAL)이 비었다"); }
    } else {
        J.disp = 0;
        {   jlink_material_t m_; UINT8 wa_, wl_;                            /* §mat-hole — 읽기 재료 접근 헬퍼 (값 ← [rsi]) */
            if (!jl_hand_mat(&m_, &wa_, &wl_, 0u, w, hr)) return 0;
            g_stub_spc_req = (hr != JR_R12); g_stub_spc_done = FALSE;       /* §stk-commit — POP ESP 는 옛 꼴 (커밋·쓰기 순서) */
            if (!jit_emit_res_read_mat(e, &J, k, &fl, (UINT8)(JIT_MEMF_LOAD | JIT_MEMF_RES), &m_, wa_, wl_, FALSE, FALSE))
                { g_stub_spc_req = FALSE; g_jlink_place_why = "jit_link_access:642"; return 0; }
            g_stub_spc_req = FALSE; }
    }
    if (g_stub_spc_done) {                                                 /* §stk-commit — 스텁이 SP 를 커밋했다 */
        g_stub_spc_done = FALSE;
        { if (e->overflow) g_jlink_place_why = "jit_link_access:sp-stub(overflow)"; return e->overflow ? 0 : 1; }
    }
    /* ★§mem-b — SP 커밋의 플래그 중립 판: 폭 = SS.D 를 `ss_ash`(0/16) 시프트로 (B 판 = BMI2 · A 판 = 괄호 안 CL 시프트).
     *   lo = ((esp+dsp) << ash) >> ash (32 비트) · hi = (esp >> (32−ash)) << (32−ash) (64 비트 — 32 이면 0) · esp = hi + lo.
     *   ★RSI 는 POP 의 값이 산다 — 임시는 RDI·R11·RCX(대피). */
    if (JIT_IS_SS32B0(g_xlate_mode)) {
        /* §flat-axis · §z0-axis — SS.D = 1: esp = esp ± w (32 비트, 플래그 무관 `lea`) */
        int dsp = (recipe == 4u) ? -(int)w : (int)w;
        je_rex_x(e, 4u, JR_R12, JR_NONE, JR_R12); je_u8(e, 0x8D); je_mem(e, JR_R12, JR_R12, JR_NONE, 0, dsp, 1);   /* lea r12d,[r12+dsp] — ESP 집 */
        { if (e->overflow) g_jlink_place_why = "jit_link_access:sp-flat(overflow)"; return e->overflow ? 0 : 1; }
    }
    {   int dsp = (recipe == 4u) ? -(int)w : (int)w;
        je_u8(e, 0x51);                                                  /* push rcx */
        je_load_d(e, JR_RCX, 4u, JR_BASE, (int)offsetof(jit_cpu_t, ss_ash));
        je_rex_x(e, 4u, JR_RDI, JR_NONE, JR_R12); je_u8(e, 0x8D); je_mem(e, JR_RDI, JR_R12, JR_NONE, 0, dsp, 1);   /* lea edi,[r12+dsp] */
        jx_open(e);                                                      /* §stub-a — A 판은 시프트 넷을 괄호 안 (CL 개수) */
        if (g_mem_b) { je_shlx(e, 4u, JR_RDI, JR_RDI, JR_RCX); je_shrx(e, 4u, JR_RDI, JR_RDI, JR_RCX); }
        else { je_u8(e, 0xD3); je_u8(e, 0xE7); je_u8(e, 0xD3); je_u8(e, 0xEF); }   /* shl edi, cl ; shr edi, cl */
        je_not(e, 4u, JR_RCX); je_lea_w(e, 4u, JR_RCX, JR_RCX, 33);   /* ecx = 32 − ash */
        if (g_mem_b) { je_shrx(e, 8u, JR_R11, JR_R12, JR_RCX); je_shlx(e, 8u, JR_R11, JR_R11, JR_RCX); }   /* hi — ESP 집 읽기 */
        else { je_mov_rr64(e, JR_R11, JR_R12); je_u8(e, 0x49); je_u8(e, 0xD3); je_u8(e, 0xEB); je_u8(e, 0x49); je_u8(e, 0xD3); je_u8(e, 0xE3); }   /* shr r11, cl ; shl r11, cl */
        jx_close(e);
        je_lea_bi(e, 4u, JR_R12, JR_R11, JR_RDI, 0);                     /* esp = hi + lo — ESP 집 */
        je_u8(e, 0x59);                                                  /* pop rcx */
        { if (e->overflow) g_jlink_place_why = "jit_link_access:sp-b(overflow)"; return e->overflow ? 0 : 1; }
    }
}
static int jf_blk_stk(jit_emit_t *e, unsigned kind, UINT8 w, UINT32 k, BOOLEAN term);
/* 스택 구멍 (3 팝 · 4 푸시) — 값 = RSI · 블록 자리 표 (`jf_blk_stk`) · 축 밖이면 `jf_stk_acc` → 구멍 길이 기록.
 *   못 내면 길이·자리 표를 되돌리고 0. */
static int jf_stk_hole(jit_emit_t *e, UINT8 recipe, UINT8 w, UINT32 k, BOOLEAN term)
{
    const UINT32 h0 = e->len;
    const UINT16 sts0 = e->sts_n ? *e->sts_n : 0u, prc0 = e->prc_n ? *e->prc_n : 0u;
    const int rb = jf_blk_stk(e, (recipe == 4u) ? 1u : 0u, w, k, term);
    const int r = (rb >= 0) ? rb : jf_stk_acc(e, recipe, w, (recipe == 4u) ? JR_RSI : JLINK_NO_HR, (recipe == 3u) ? JR_RSI : 0u, k, 1u, term);
    if (!r || e->overflow) {
        e->len = h0; e->overflow = 0; if (e->sts_n) *e->sts_n = sts0; if (e->prc_n) *e->prc_n = prc0;
        return 0;
    }
    jlink_hole_bound_note(recipe, e->len - h0);
    g_jlink_res_placed++;
    return 1;
}

/* 재료 구멍 (레시피 0) — 재료 바이트와 EA 로 잔류 접근을 낸다:
 *   그릇은 디코더의 EA 에서 곧장.  재료 = `op reg, [rsi]` 한 명령 (잔류 접근 · 덧셈 레지스터 없음).
 *   의도 `memf` = LOAD (mov 적재) · STORE (mov 저장) · ALURM (op r,[m]) · CMPTST (cmp/test) · RMW|LOAD ([m] op= r).
 *   wfa = 폭 | 읽음 0x10 | 씀 0x20 · wfl = 재료 길이 | `wbits` (JF_FL 재료가 게스트 플래그를 세움 · JF_TO_RSI 재료가 값을 ESI 로).
 *   재료 안 즉치(`imm_off` ≠ 0): 자리 규칙은 `jf_imm_site` 와 같고, 접근 헬퍼가 재료를 놓는 사본마다 자리를 적는다 (`jlink_mat_put`). */
typedef struct { UINT8 off, hole_w, field_w; UINT32 guest_at, k; } jf_msite_t;
#define JF_FL     0x40u
#define JF_TO_RSI 0x10u   /* 재료의 값 레지스터 (wfl 비트 4·5 — je_wfl_dst): RSI */
#define JF_TO_R11 0x20u   /*                                                 R11 */
#define JF_DEFER  0x80u
/* 지연 커밋 (SMC bail 을 명령 끝으로 — 부르는 쪽이 낸다) */
/* §blk-acc 자리 표 · 메모리 접근 헬퍼 (emit/mem.jem) 는 jit_stub2.inc 에서 include 된다 (스텁 판이 같이 부른다). */
#include "jem_alu.inc"
#include "jem_reg.inc"

/* 스택 자리 (값 = RSI · 폭 2·4) — 축 (종류 · 폭 · 게이트 부류).  종류: JBS_POP (SS:[ESP] 읽기 + SP 커밋) · JBS_PUSH (SS:[ESP−w] 쓰기 + SP 커밋) ·
 *   JBS_BP (SS:[EBP] 읽기 — LEAVE · SP 를 안 만진다).
 *   [PUSH: mov r11, rsi] → lea esi,[집+dsp] → [PUSH: r11 꼴 재료가 항등이 아니면] → `call` 스텁 · 자리 표 한 줄 → [읽기: r11 꼴 재료] → SP 커밋.
 *   SP 커밋: FLAT · Z0 · ZD (SS.D = 1) = `lea r12d,[r12±w]` · 일반 게이트 = 스텁이 (SP 폭 접기 kw 비트 128 · 커밋 fl 비트 128). */
enum { JBS_POP = 0, JBS_PUSH, JBS_BP };
/* 스택 자리가 블록 자리 표를 타나 (`jf_stk_acc` · SS:[EBP] 읽기의 스텁 판 판정).  -1 = 축 밖 · 0 = 못 냈다 · 1 = 냈다 */
static int jf_blk_stk(jit_emit_t *e, unsigned kind, UINT8 w, UINT32 k, BOOLEAN term)
{
    const unsigned push = (kind == JBS_PUSH) ? 1u : 0u;
    if (!jit_stub_on() || !jit_stub_frag_on() || k > JIT_MAX_INSN || (w != 2u && w != 4u)) return -1;
    if (kind == JBS_BP && g_jit_reg_home[5] == JR_NONE) return -1;
    const unsigned cls = JIT_IS_FLAT(g_xlate_mode) ? JBA_FLAT : JIT_IS_ZD(g_xlate_mode) ? JBA_ZD : JIT_IS_Z0(g_xlate_mode) ? JBA_Z0
                       : (g_xc.inl && !g_stub_spc_req && (g_xc.v86 || JIT_IS_EU16(g_xlate_mode))) ? JBA_V86
                       : (g_xc.inl && !g_stub_spc_req && JIT_IS_EU32(g_xlate_mode)) ? JBA_S32 : JBA_GATE;
    jlink_material_t m, t_; const jlink_material_t *o; UINT8 wa, wl_;
    if (!jl_hand_mat(&m, &wa, &wl_, push, w, push ? JR_R11 : JR_RSI)) return -1;
    const UINT8 need = push ? JE_WFA_WR : JE_WFA_RD;
    if ((wa & 0xFu) != w || (wa & need) != need || !(o = jit_mat_r11(&m, &t_))) return -1;
    const UINT8 ix = (UINT8)JIT_SHELL_IX(1u, (UINT8)((push ? JIT_MEMF_STORE : JIT_MEMF_LOAD) | JIT_MEMF_RES));
    const UINT8 fl = (UINT8)(jit_stub_flbits(VM_SEG_SS) | (push ? (term ? 2u : 0u) : ((jit_dev_first_ok(w, FALSE) && jit_dev_direct_ok()) ? 1u : 0u)));
    const BOOLEAN ident = push && stub_mat_is_r11_ident(o, (w == 4u) ? 2u : 1u);
    return jem_blk_stk_tab[kind][w == 4u][cls](e, k, ix, fl, ident ? (const jlink_material_t *)0 : o);
}

/* `memf` 그대로 (RES · NOVAR 를 부르는 쪽이 정한다) · `fl` = 그 자리의 잔류 · `add` = EA 에 더할 호스트 레지스터 (0 = 없음 —
 *   있으면 블록 자리 표를 안 탄다: 그 표의 머리는 덧셈을 모른다) */
/* 재료 구멍의 핵심 — 첫 접근 사실 `wfa` · `wfl` (길이 | 값 레지스터 | FL | DEFER) 을 받는다 · `term` = 종결자 (쓰기는 지연 커밋) */
static int jf_mat_hole_core(jit_emit_t *e, const jlink_material_t *md, const dmodrm_t *rmo, UINT32 k, UINT8 memf, UINT8 w, UINT8 wfa, UINT8 wfl,
                            const jf_msite_t *site, UINT8 fl, UINT8 add, BOOLEAN term)
{
    if (!md->ni) jit_strict_die("§mat-desc", "꼴에 사실 없는 재료 — 그건 proc 굽기 · DSL 링크 프레임의 입구뿐");
    const BOOLEAN wr = (memf & (JIT_MEMF_STORE | JIT_MEMF_RMW)) != 0u;
    const BOOLEAN defer = (wfl & JF_DEFER) != 0u || (wr && term);
    jlink_material_t m = *md;
    if (site && e->imp_n && !g_imp_bad) {
        if (site->hole_w != site->field_w || site->hole_w < 2u) g_imp_bad = 1u;
        else { m.site[0].off = site->off; m.site[0].size = site->hole_w; m.site[0].src = (UINT16)(g_xlate_cum[k] + site->guest_at); m.nsite = 1u; }
    }
    jea_t J; __builtin_memset(&J, 0, sizeof J);
    J.seg = rmo->seg; J.base = rmo->base; J.index = rmo->index; J.disp = rmo->disp;
    J.a32 = (UINT8)(rmo->a32 != 0u); J.shift = rmo->shift; J.w = w; J.add = add;
    J.base_w  = (J.base  != 0xFFu) ? lop_addr_regw(J.a32) : 0u;
    J.index_w = (J.index != 0xFFu) ? lop_addr_regw(J.a32) : 0u;
    const UINT32 h0 = e->len;
    const UINT16 sts0 = e->sts_n ? *e->sts_n : 0u, prc0 = e->prc_n ? *e->prc_n : 0u;
    if (wr && term) g_xs.term_store = TRUE;
    const BOOLEAN r = wr ? jit_emit_res_write_mat(e, &J, k, &fl, memf, &m, wfa, wfl, defer, FALSE, TRUE)
                         : jit_emit_res_read_mat(e, &J, k, &fl, memf, &m, wfa, wfl, TRUE, defer);
    if (!r || e->overflow) {
        e->len = h0; e->overflow = 0; if (e->sts_n) *e->sts_n = sts0; if (e->prc_n) *e->prc_n = prc0;
        return 0;
    }
    jlink_hole_bound_note(0u, e->len - h0);
    g_jlink_res_placed++;
    return 1;
}
static int jf_mat_hole_xa(jit_emit_t *e, const jlink_material_t *md, const dmodrm_t *rmo, UINT32 k, UINT8 memf, UINT8 w, UINT8 wbits,
                          const jf_msite_t *site, UINT8 fl, UINT8 add)
{
    const BOOLEAN wr = (memf & (JIT_MEMF_STORE | JIT_MEMF_RMW)) != 0u, rd = (memf & JIT_MEMF_STORE) == 0u;
    /* 재료가 여러 명령이면 사실(wfa · wfl)은 첫 명령의 것 (길이가 재료와 달라 창을 안 고른다) */
    const BOOLEAN multi = md->ni > 1u;
    const UINT8 wfa = multi ? jmat_wfa1(md) : (UINT8)(w | (rd ? 0x10u : 0u) | (wr ? 0x20u : 0u));
    const UINT8 wfl = multi ? (UINT8)((md->f[0].len & 0xFu) | (wbits & 0xF0u)) : (UINT8)(md->len | wbits);
    return jf_mat_hole_core(e, md, rmo, k, memf, w, wfa, wfl, site, fl, add, FALSE);
}
static int jf_mat_hole_x(jit_emit_t *e, const jlink_material_t *md, const dmodrm_t *rmo, UINT32 k, UINT8 memf, UINT8 w, UINT8 wbits,
                         const jf_msite_t *site, UINT8 fl)
{
    return jf_mat_hole_xa(e, md, rmo, k, memf, w, wbits, site, fl, 0u);
}
static int jf_mat_hole(jit_emit_t *e, const jlink_material_t *md, const dmodrm_t *rmo, UINT32 k, UINT8 memf, UINT8 w, UINT8 wbits,
                       const jf_msite_t *site)
{
    return jf_mat_hole_x(e, md, rmo, k, (UINT8)(memf | JIT_MEMF_RES | JIT_MEMF_NOVAR), w, wbits, site, 1u);
}


/* ══ 꼴 재료 = 정적 레코드 (DESIGN-JIT-EMIT-C §8.1) — `op reg, [rsi]` (ALU 00–3B · TEST 84/85 · MOV 88–8B) 는 (옵코드 · 폭 · 값 레지스터)
 *   로 정해진다.  시작할 때 다 만들고 (r11 꼴 포함 — `jmat_seal`) 꼴은 주소만 넘긴다.  [옵코드 38][폭 2 = 66 접두][집 16]. */
static jlink_material_t g_jf_mat_rm[38][2][16], g_jf_mat_rm_r[38][2][16];
static inline unsigned jf_mrm_ix(UINT8 op)
{
    return (op < 0x40u) ? (unsigned)((op >> 3) * 4u + (op & 3u)) : (op <= 0x85u) ? 32u + (op & 1u) : 34u + (unsigned)(op - 0x88u);
}
static inline const jlink_material_t *jf_mat_rm(UINT8 op, UINT8 w, UINT8 hr) { return &g_jf_mat_rm[jf_mrm_ix(op)][w == 2u][hr & 15u]; }
static void jf_mat_rm_init(void)
{
    static const UINT8 ops[] = { 0x84, 0x85, 0x88, 0x89, 0x8A, 0x8B };
    for (unsigned i = 0; i < 38u; i++) {
        const UINT8 op = (i < 32u) ? (UINT8)((i / 4u) * 8u + (i & 3u)) : ops[i - 32u];
        for (unsigned w2 = 0; w2 < 2u; w2++) {
            const UINT8 w = (op & 1u) ? (w2 ? 2u : 4u) : 1u;
            for (unsigned hr = 0; hr < 16u; hr++) {
                jlink_material_t *m = &g_jf_mat_rm[i][w2][hr];
                jmat_begin(m);                                   /* 폭 2·4 는 REX 0x40|R 를 늘 낸다 (REG 구멍) */
                jmat_add(m, w == 2u, (w != 1u) ? (UINT8)(0x40u | ((hr >> 3) << 2)) : 0u, op, 0u, (UINT8)hr, 0u, 0u, 0u, 0u);
                jmat_seal(m, &g_jf_mat_rm_r[i][w2][hr]);
            }
        }
    }
}
/* `op [rsi], imm(w)` (80/81 /n · C6/C7 /0 · F6/F7 /0) — 즉치 0 인 틀을 (옵코드 6 · /n 8 · 폭 2) 시작 때 만든다 (r11 꼴 포함).
 *   접근마다 틀 둘을 복사하고 즉치 (명령 끝 w 바이트) · 즉치 자리 (§imm-patch) 만 쓴다 — 인코딩은 안 한다. */
static jlink_material_t g_jf_mat_mi[6][8][2], g_jf_mat_mi_r[6][8][2];
static inline unsigned jf_mmi_ix(UINT8 o0) { return (o0 <= 0x81u) ? (unsigned)(o0 & 1u) : (o0 <= 0xC7u) ? 2u + (o0 & 1u) : 4u + (o0 & 1u); }
static void jf_mat_mi_init(void)
{
    static const UINT8 o0s[6] = { 0x80, 0x81, 0xC6, 0xC7, 0xF6, 0xF7 };
    for (unsigned i = 0; i < 6u; i++)
        for (unsigned rg = 0; rg < 8u; rg++)
            for (unsigned w2 = 0; w2 < 2u; w2++) {
                const UINT8 w = (o0s[i] & 1u) ? (w2 ? 2u : 4u) : 1u;
                jlink_material_t *m = &g_jf_mat_mi[i][rg][w2];
                jmat_begin(m);
                jmat_add(m, w == 2u, 0u, o0s[i], 0u, (UINT8)rg, 0u, 0u, w, 0u);
                jmat_seal(m, &g_jf_mat_mi_r[i][rg][w2]);
            }
}
static const jlink_material_t *jf_mat_mi(jlink_material_t *m, jlink_material_t *r, UINT8 o0, UINT8 rg, UINT8 w, UINT32 v, const jf_msite_t *site, const jit_emit_t *e)
{
    const jlink_material_t *t = &g_jf_mat_mi[jf_mmi_ix(o0)][rg & 7u][w == 2u];
    *m = *t;
    __builtin_memcpy(&m->b[m->len - w], &v, w);                           /* 즉치 = 명령 끝 */
    if (site && e->imp_n && !g_imp_bad) {
        if (site->hole_w != site->field_w || site->hole_w < 2u) g_imp_bad = 1u;
        else { m->site[0].off = site->off; m->site[0].size = site->hole_w; m->site[0].src = (UINT16)(g_xlate_cum[site->k] + site->guest_at); m->nsite = 1u; }
    }
    if (t->r11p) {                                                        /* r11 꼴 — 틀 + REX 한 바이트만큼 민 자리 */
        const UINT8 d = (UINT8)(t->r11p->len - t->len);
        *r = *t->r11p;
        __builtin_memcpy(&r->b[r->len - w], &v, w);
        r->nsite = m->nsite;
        for (unsigned q = 0; q < m->nsite; q++) { r->site[q] = m->site[q]; r->site[q].off = (UINT8)(r->site[q].off + d); }
        m->r11p = r;
    }
    return m;
}
/* ══ 손 꼴의 정적 재료 (§8.1 · DESIGN-JIT-EMIT-C §9.6) — 재료를 정하는 값 (짓는 법 · 폭 · 레지스터 · 하위 연산) 이 몇 가지뿐이라 열쇠마다 칸
 *   하나를 두고 처음 쓸 때 짓는다 (r11 꼴 포함 — `jmat_seal`).  다음부터는 주소만 넘긴다 — 번역마다 인코딩 · r11 꼴 다시 만들기가 없다. */
typedef struct { jlink_material_t m, r; UINT8 ok; } jf_smat_t;
#define JF_SMAT(slot_, BUILD) ({ jf_smat_t *const s_ = (slot_);                                                       \
    if (__builtin_expect(!s_->ok, 0)) { jlink_material_t *const M = &s_->m; jmat_begin(M); BUILD; jmat_seal(M, &s_->r); s_->ok = 1u; } \
    (const jlink_material_t *)&s_->m; })
/* 즉치가 든 재료 — 즉치 0 틀 (`t`) 의 사본에 값 (명령 끝 `iw` 바이트) 을 쓰고, 즉치 자리 (§imm-patch) 를 재료와 r11 꼴 둘 다에 적는다
 *   (`jf_mat_hole_core` 의 자리 판정 그대로 — 부른 쪽은 거기에 자리를 다시 안 넘긴다).  r11 꼴은 틀의 것을 옮긴 사본 (`r`). */
static const jlink_material_t *jf_smat_imm(jlink_material_t *m, jlink_material_t *r, const jlink_material_t *t, UINT32 v, UINT8 iw,
                                           const jf_msite_t *site, UINT32 k, const jit_emit_t *e)
{
    *m = *t;
    __builtin_memcpy(&m->b[m->len - iw], &v, iw);
    if (site && e->imp_n && !g_imp_bad) {
        if (site->hole_w != site->field_w || site->hole_w < 2u) g_imp_bad = 1u;
        else { m->site[0].off = site->off; m->site[0].size = site->hole_w; m->site[0].src = (UINT16)(g_xlate_cum[k] + site->guest_at); m->nsite = 1u; }
    }
    if (t->r11p) {
        const UINT8 d = (UINT8)(t->r11p->len - t->len);
        *r = *t->r11p;
        __builtin_memcpy(&r->b[r->len - iw], &v, iw);
        r->nsite = m->nsite;
        for (unsigned q = 0; q < m->nsite; q++) { r->site[q] = m->site[q]; r->site[q].off = (UINT8)(r->site[q].off + d); }
        m->r11p = r;
    }
    return m;
}
/* 자리별 칸 — [폭 첨자 (1 · 2 · 4)][레지스터 16] 같은 작은 정의역 */
static jf_smat_t g_sm_mov_m0r[3][16], g_sm_mov_rm0[3][16], g_sm_movx16, g_sm_esi16[2], g_sm_unary[4][3], g_sm_setcc[16],
                 g_sm_xchg[2][3][16], g_sm_imul[2][2][16], g_sm_movzx[4][2][16], g_sm_muldiv[8][3], g_sm_farptr[2], g_sm_bit[8][2],
                 g_sm_shift[8][3][2], g_sm_shld[4][2][16][2], g_sm_bscan[2][2];
static inline unsigned jf_wi3(UINT8 w) { return (w == 1u) ? 0u : (w == 2u) ? 1u : 2u; }
static inline const jlink_material_t *jf_sm_mov_m0r(UINT8 w, UINT8 hr) { return JF_SMAT(&g_sm_mov_m0r[jf_wi3(w)][hr & 15u], jmat_mov_m0r(M, w, hr)); }
static inline const jlink_material_t *jf_sm_mov_rm0(UINT8 w, UINT8 hr) { return JF_SMAT(&g_sm_mov_rm0[jf_wi3(w)][hr & 15u], jmat_mov_rm0(M, w, hr)); }

/* 꼴의 재료 접근 — 방출 함수 `xm_rd` · `xm_wr` (emit/macc.jem) 가 접근 헬퍼를 부른다.  못 고른 길 (A 판 · 먼 착지 쓰기) 만 C 로 잇는다.
 *   `wbits` = 재료 사실의 FL 비트 (재료가 플래그를 세운다).  못 내면 길이 · 자리 표 · 착지를 되돌리고 0. */
static int jf_xm(jit_emit_t *e, const jlink_material_t *m, const dmodrm_t *rmo, UINT32 k, UINT8 memf, UINT8 w, UINT8 wbits)
{
    memf = (UINT8)(memf | JIT_MEMF_RES | JIT_MEMF_NOVAR);
    const BOOLEAN wr = (memf & (JIT_MEMF_STORE | JIT_MEMF_RMW)) != 0u, rmw = (memf & JIT_MEMF_RMW) != 0u;
    const UINT8 wfa = (UINT8)(w | ((memf & JIT_MEMF_STORE) ? 0u : 0x10u) | (wr ? 0x20u : 0u)), wfl = (UINT8)(m->len | wbits);
    const UINT8 wi = (UINT8)jit_proc_wi(w), ix = (UINT8)JIT_SHELL_IX(1u, memf);
    const UINT32 h0 = e->len;
    const UINT16 sts0 = e->sts_n ? *e->sts_n : 0u, prc0 = e->prc_n ? *e->prc_n : 0u;
    UINT8 fb = 0u, fl = 1u;
    int r = (rmo->seg < 6u)
        ? (wr ? jem_xm_wr_tab[rmw](e, (UINT8)(rmo->a32 != 0u), rmo->base, rmo->index, rmo->shift, rmo->disp, rmo->seg, w, wi, k, ix,
                                   (UINT8)JIT_SHELL_IX(1u, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES | (memf & JIT_MEMF_NOVAR))), wfa, wfl, m, &fl, &fb)
              : jem_xm_rd_tab(e, (UINT8)(rmo->a32 != 0u), rmo->base, rmo->index, rmo->shift, rmo->disp, rmo->seg, w, wi, k, ix, wfa, wfl, m, &fb))
        : (fb = 1u, 1);
    if (r && fb == 1u) {                                                  /* A 판 · 먼 착지 쓰기 — C 로 잇는다 */
        jea_t J; __builtin_memset(&J, 0, sizeof J);
        J.seg = rmo->seg; J.base = rmo->base; J.index = rmo->index; J.disp = rmo->disp;
        J.a32 = (UINT8)(rmo->a32 != 0u); J.shift = rmo->shift; J.w = w;
        J.base_w  = (J.base  != 0xFFu) ? lop_addr_regw(J.a32) : 0u;
        J.index_w = (J.index != 0xFFu) ? lop_addr_regw(J.a32) : 0u;
        r = wr ? jit_emit_res_write_fb(e, &J, k, &fl, memf, m, wfa, wfl, FALSE, FALSE) : jit_emit_res_read_fb(e, &J, k, &fl, memf, m);
    }
    if (!r || fb == 3u || e->overflow) {
        e->len = h0; e->overflow = 0; if (e->sts_n) *e->sts_n = sts0; if (e->prc_n) *e->prc_n = prc0;
        return 0;
    }
    jlink_hole_bound_note(0u, e->len - h0);
    g_jlink_res_placed++;
    return 1;
}

/* SS:[(E)BP] 읽기 (구멍 10 — LEAVE) — 값을 ESI 로 · 블록 자리 표 (`jf_blk_stk` JBS_BP) · 축 밖이면 잔류 읽기 재료 접근 헬퍼.
 *   주소 폭은 SS.D (런타임) · SP 를 안 만진다.  못 내면 되돌리고 0. */
static int jf_bp_read(jit_emit_t *e, UINT8 w, UINT32 k)
{
    jea_t J; __builtin_memset(&J, 0, sizeof J);
    J.base = 5u; J.base_w = 4u; J.index = 0xFFu; J.index_w = 0u; J.shift = 0u;
    J.seg = VM_SEG_SS; J.a32 = JEA_A32_STACK; J.w = w; J.add = 0u; J.disp = 0;
    jlink_material_t m; UINT8 wa, wl, fl = 1u;
    if (!jl_hand_mat(&m, &wa, &wl, 0u, w, JR_RSI)) return 0;
    const UINT32 h0 = e->len;
    const UINT16 sts0 = e->sts_n ? *e->sts_n : 0u, prc0 = e->prc_n ? *e->prc_n : 0u;
    const int rb = jf_blk_stk(e, 2u, w, k, FALSE);
    if (!((rb >= 0) ? rb : jit_emit_res_read_mat(e, &J, k, &fl, (UINT8)(JIT_MEMF_LOAD | JIT_MEMF_RES), &m, wa, wl, FALSE, FALSE)) || e->overflow) {
        e->len = h0; e->overflow = 0; if (e->sts_n) *e->sts_n = sts0; if (e->prc_n) *e->prc_n = prc0;
        return 0;
    }
    jlink_hole_bound_note(10u, e->len - h0);
    g_jlink_res_placed++;
    return 1;
}


/* proc 목표 — 재배치 표에 칸이 있고 이 모드의 proc 이 구워졌을 때 (블록 없는 판 = NULL 이 아닌 표지) */
static inline UINT8 *jf_proc_to(const jit_emit_t *e, unsigned ix)
{
    if (!e->prc_n) return (UINT8 *)(UINTN)1u;
    if (*e->prc_n >= JIT_PRC_MAX) { g_xs.jf_short = TRUE; return (UINT8 *)0; }   /* 블록의 재배치 표가 찼다 — 블록 끝 */
    return jit_stkproc_target(ix, jit_xlate_mode_now());
}
static inline void jf_imm_bad(const jit_emit_t *e) { if (e->imp_n && !g_imp_bad) g_imp_bad = 1u; }
/* 긴 고정 꼴의 자리 확인 — 꼴 몸의 최악 길이 `n` (플래그 내리기·올리기 포함) */
static inline BOOLEAN jf_room_n(const jit_emit_t *e, UINT32 n) { if (e->len + n + JIT_INSN_GLUE <= e->cap) return TRUE; g_xs.jf_short = TRUE; return FALSE; }
#define JF_LONG 128u
/* 명령 꼴의 방출 함수 (emit/fe.jem → build/jem_fe.inc) */
#include "jem_fe.inc"
enum { JM_RSI, JM_RDI, JM_R8, JM_R9, JM_R10, JM_R11 };   /* fe.jem 의 mov64 · alu_rdi · and_ri · zx32 레지스터 색인 */
enum { JM_ADD, JM_SUB, JM_CMP, JM_OR };                 /* fe.jem 의 alu_rdi 연산 */
/* SP 되돌림 기록 (레시피 6 — op 머리): 이 명령(k)이 SP 를 옮긴다 — bail 하면 디스패처가 SP 를 지금 값으로 되돌린다 */
static int jf_sp_undo(jit_emit_t *e, UINT32 k)
{
    const UINT32 h0 = e->len;
    (void)jem_sp_undo_tab(e, k);                                                 /* ESP 집 — 고정 매핑 ESP→R12 */
    if (e->overflow) { e->len = h0; e->overflow = 0; return 0; }
    g_xs.spundo = TRUE;
    jlink_hole_bound_note(6u, e->len - h0);
    g_jlink_res_placed++;
    return 1;
}

/* ── 흐름 proc 셸 — 값 → parg · call · 새 rip (꼴 여섯: 인자 칸 · 0 확장 · 16 비트 IP) ── */
static const struct { UINT8 n, pa[3], zx[3], ip16; } JT_FLOWV[6] = {
    { 2u, { 0u, 2u, 0u }, { 0u, 0u, 0u }, 0u },   /* INT · IRET · RETF pm */
    { 0u, { 0u, 0u, 0u }, { 0u, 0u, 0u }, 1u },   /* RETF rm */
    { 1u, { 0u, 0u, 0u }, { 1u, 0u, 0u }, 1u },   /* RETF imm rm */
    { 2u, { 0u, 2u, 0u }, { 0u, 0u, 0u }, 1u },   /* CALLF rm */
    { 1u, { 0u, 0u, 0u }, { 0u, 0u, 0u }, 1u },   /* JMPF rm */
    { 3u, { 0u, 1u, 2u }, { 0u, 0u, 0u }, 0u },   /* CALLF · JMPF pm */
};
static void jfe_flow(jit_emit_t *e, unsigned var, const UINT32 *v, UINT8 *to, UINT32 k)
{
    const unsigned n = JT_FLOWV[var].n;
    (void)jem_flow_tab[var](e, n > 0u ? v[0] : 0u, n > 1u ? v[1] : 0u, n > 2u ? v[2] : 0u, to, k);
}

/* ── CLD · STD · CWD · CDQ (플래그 내리기 · 몸 · 올리기) — var 0 CLD · 1 STD · 2 CWD · 3 CDQ ── */
static void jfe_flagx(jit_emit_t *e, unsigned var)
{
    (void)jem_flagx_tab[var](e);
}

/* ── ENTER — `imm` = alloc | level<<16 · w4 = 폭 4 ── */
static void jfe_enter(jit_emit_t *e, BOOLEAN w4, UINT32 imm, UINT32 k)
{
    (void)jem_enter_tab[w4 ? 1u : 0u](e, imm, k, (UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_HELPER_ENTER_BAIL, 1u)));
}

/* ── IN/OUT — 즉치 포트 `ip` · IN · 폭 `sz` · CS.D `rw4` · 값 = 포트 · 다음 rip ── */
static void jfe_io(jit_emit_t *e, BOOLEAN ip, BOOLEAN in, UINT8 sz, BOOLEAN rw4, UINT32 port, UINT32 next, UINT32 k)
{
    (void)jem_io_tab[ip ? 1u : 0u](e, port, (UINT32)(sz | (in ? 0x100u : 0u) | (ip ? 0x200u : 0u)), next, k,
                                  (UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(rw4 ? JSTUB_JIT_HELPER_INOUT_RW4 : JSTUB_JIT_HELPER_INOUT_RW2, 1u)));
}

/* ── LOOP · JCXZ/JECXZ — taken rel32 자리 = 조건 종결자의 분기 자리 ── */
static void jfe_loop(jit_emit_t *e, BOOLEAN loop, BOOLEAN a32)
{
    (void)jem_loop_tab[loop ? 1u : 0u][a32 ? 1u : 0u](e);
}

/* ── JMP rel (플래그 내리기 · 올리기 · rip 셋) ── */
static void jfe_jmp(jit_emit_t *e, BOOLEAN w4, UINT32 target)
{
    (void)jem_jmp_rip_tab[w4 ? 1u : 0u](e, target);
}

static int jf_shell_call(jit_emit_t *e, UINT32 k, unsigned ix);
/* 흐름 proc 셸 (종결자 — INT · IRET · far CALL/JMP · RETF): 값들을 인자 칸(parg)에 → call proc → 새 rip = 반환 ESI.
 *   `pa[i]` = 인자 칸 번호 · `zx16[i]` = 싣고 0 확장 (16 비트 값) · `ip16` = 새 IP 를 16 비트로 접는다 (리얼·V86 판).
 *   즉치는 접힌 값이라 자리를 못 믿는다.  proc 의 쓰기는 종결자 규약 (`term` 1) — 표지가 서면 꼬리가 지운다. */
static int jf_flow_shell(jit_emit_t *e, UINT32 k, unsigned ix, const UINT32 *v, const UINT8 *pa, const UINT8 *zx16, unsigned n, BOOLEAN ip16)
{
    unsigned var = 0;
    for (; var < 6u; var++) {
        if (JT_FLOWV[var].n != n || JT_FLOWV[var].ip16 != (UINT8)ip16) continue;
        unsigned i = 0;
        for (; i < n; i++) if (JT_FLOWV[var].pa[i] != pa[i] || JT_FLOWV[var].zx[i] != zx16[i]) break;
        if (i == n) break;
    }
    if (var == 6u) return 0;
    BOOLEAN tst = FALSE;
    if (!jit_stub_on() || !jit_stkproc_get_t(ix, g_xlate_mode, 1, &tst)) return 0;
    UINT8 *const to = jf_proc_to(e, ix);
    if (!to || !jf_room_n(e, JF_LONG)) return 0;
    jfe_flow(e, var, v, to, k);
    if (n) jf_imm_bad(e);
    if (tst) g_xs.term_store = TRUE;
    if (e->fx) e->fx->ends_branch = 1u;
    return !e->overflow;
}

/* proc 셸의 `call rel32`: rel32 는 0 · 재배치 표(`g_prc`)에 (자리 · 목표 = 이 모드의 proc · k).
 *   목표 proc 은 축이 고른 첨자 `ix` — 부르는 꼴이 `jit_stkproc_get` 으로 구워 두었다.  못 내면 0 (길이 되돌림). */
static int jf_shell_call(jit_emit_t *e, UINT32 k, unsigned ix)
{
    UINT8 *const to = jf_proc_to(e, ix);
    if (!to) return 0;
    if (e->len + 5u > e->cap) { e->overflow = 1; g_xs.jf_short = TRUE; return 0; }
    UINT8 *const d = e->buf + e->len;
    const UINT64 w = 0xE8u;                                           /* E8 00 00 00 00 — rel32 는 재배치가 메운다 */
    __builtin_memcpy(d, &w, 5);
    if (e->prc_n) { g_prc[*e->prc_n].off = e->len + 1u; g_prc[*e->prc_n].to = to; g_prc[*e->prc_n].k = k; (*e->prc_n)++; }
    e->len += 5u;
    return 1;
}

/* [m] op= imm · [m] op= r (ADD..XOR) 의 proc 셸 — 스텁 판 · 세그먼트 ≤ GS · 이 모드의 proc 이 구워졌을 때.
 *   imm: `mov r9d, imm32 ; lea esi, EA ; call` · r: `lea esi, EA ; call` — proc 은 폭 · 연산 · PE · (원천 레지스터) · 세그먼트가 고른다.
 *   EA 는 집에서 곧장 (16 비트 주소면 0 확장).
 *   -1 = 셸이 아니다 (인라인 RMW 재료로) · 0 = 못 냈다 · 1 = 냈다.  `ix` = 축이 고른 proc. */
static int jf_ea_shell(jit_emit_t *e, UINT32 k, unsigned ix, const dmodrm_t *rmo, BOOLEAN imm, UINT32 v, UINT8 iw, UINT32 guest_imm_at)
{
    if (!jit_stkproc_get(ix, g_xlate_mode)) return -1;
    if (rmo->shift > 3u || (rmo->base != 0xFFu && rmo->base >= 8u) || (rmo->index != 0xFFu && rmo->index >= 8u)) return 0;
    const UINT32 l0 = e->len; const UINT8 imp0 = e->imp_n ? *e->imp_n : 0u, bad0 = g_imp_bad;
    if (imm) {
        UINT32 at;
        (void)jem_r9_imm_tab(e, v, &at);                                     /* mov r9d, imm32 */
        jf_imm_site(e, k, at, 4u, iw, guest_imm_at);
    }
    const UINT32 h0 = e->len;
    const UINT8 hb = (rmo->base  != 0xFFu) ? g_jit_reg_home[rmo->base]  : JR_NONE;
    const UINT8 hi = (rmo->index != 0xFFu) ? g_jit_reg_home[rmo->index] : JR_NONE;
    if (hb == JR_NONE && hi == JR_NONE) (void)jem_ea_const_tab[rmo->a32 ? 1u : 0u](e, (UINT32)rmo->disp);
    else                                                                     /* lea esi, [집 + 집*s + d] [; movzx esi, si] */
        (void)jem_ea_base_b_tab[0][hb != JR_NONE][hi != JR_NONE][(rmo->disp >= -128 && rmo->disp <= 127) ? 1u : 0u]
            [(hb != JR_NONE && hb >= 8u) || (hi != JR_NONE && hi >= 8u)][rmo->a32 ? 1u : 0u][0](e, rmo->base, rmo->index, rmo->shift, rmo->disp);
    if (e->overflow) goto fail;
    jlink_hole_bound_note(5u, e->len - h0);
    g_jlink_res_placed++;
    if (!jf_shell_call(e, k, ix)) goto fail;
    return 1;
fail:
    e->len = l0; e->overflow = 0; if (e->imp_n) *e->imp_n = imp0; g_imp_bad = bad0;
    return 0;
}
static int jf_alu_shell(jit_emit_t *e, UINT32 k, UINT8 ai, UINT8 w, const dmodrm_t *rmo, BOOLEAN imm, UINT8 reg, UINT32 v, UINT8 iw, UINT32 guest_imm_at)
{
    if (!jit_stub_on() || rmo->seg > 5u || ai >= 7u) return -1;
    const unsigned pe = (g_xlate_mode & 2u) ? 1u : 0u, wi = (w == 1u) ? 0u : (w == 2u) ? 1u : 2u;
    const unsigned ix = imm ? DSL_OPPROC_ALU2M_P_BASE + DSL_PROC_ALU2M_P_IDX(wi, ai, 0u, 0u, pe) * 6u + rmo->seg
                            : DSL_OPPROC_ALU2MR_P_BASE + (DSL_PROC_ALU2MR_P_IDX(wi, ai, 0u, 0u, pe) * 8u + reg) * 6u + rmo->seg;
    return jf_ea_shell(e, k, ix, rmo, imm, v, iw, guest_imm_at);
}
/* INC/DEC/NOT/NEG [m] 의 proc 셸 (`lea esi, EA ; call`) — proc 은 폭 · 연산 · PE · 세그먼트가 고른다 */
static int jf_unary_shell(jit_emit_t *e, UINT32 k, unsigned un, UINT8 w, const dmodrm_t *rmo)
{
    if (!jit_stub_on() || rmo->seg > 5u) return -1;
    const unsigned pe = (g_xlate_mode & 2u) ? 1u : 0u, wi = (w == 1u) ? 0u : (w == 2u) ? 1u : 2u;
    return jf_ea_shell(e, k, DSL_OPPROC_UNARYM_P_BASE + DSL_PROC_UNARYM_P_IDX(wi, un, 0u, pe) * 6u + rmo->seg, rmo, FALSE, 0u, 0u, 0u);
}

/* ★§jf-route — 명령 → `jit_fast` 의 꼴 번호 (1..48 · 0 = 다루는 꼴 없음) 를 조회 한 번으로 (DESIGN-JIT-EMIT-C §9).
 *   열쇠 = 디코드가 어차피 얻는 정적 사실: 옵코드 (0F 두 바이트면 둘째) · ModRM mod == 3 · 그룹 옵코드 (F6/F7 · FF) 의 reg.
 *   꼴은 받는 명령을 다시 판정하지 않고, 거절하면 0 을 낸다 — 다른 꼴로 «떨어지지» 않는다 (꼴 하나를 고쳐도 다른 옵코드의 행선지가
 *   안 바뀐다).  꼴 안에 남는 검사는 런타임 사실 (스텁 판 · VM 위임 마스크 · 모드) 과 꼴 안의 변종 (폭 · 연산) 뿐이다.
 *   ModRM 이 없는 옵코드는 두 칸이 같다 (다음 바이트를 mod 로 읽어도 판정이 안 갈린다).
 *   표: `g_jf_route[0F][mod3][op]` = 꼴 · 또는 JF_GRP | 그룹 번호 → `g_jf_grp[그룹][mod3][reg]`. */
#define JF_GRP 0x80u
static UINT8 g_jf_route[2][2][256], g_jf_grp[3][2][8];
static void jf_route_build(void)
{
    enum { A = 0, M = 1, R = 2 };                           /* mod 조건: 아무거나 · 메모리 (mod ≠ 3) · 레지스터 (mod = 3) */
    static const struct { UINT8 s, lo, hi, of, md; } T[] = {   /* of = 0F 두 바이트 · 뒤에 오는 줄이 앞 줄을 덮지 않는다 (먼저 선 칸이 이긴다) */
        {  2, 0x80, 0x81, 0, M }, {  2, 0x83, 0x83, 0, M }, {  2, 0xC6, 0xC7, 0, M },
        { 18, 0x80, 0x81, 0, R }, { 18, 0x83, 0x83, 0, R }, { 18, 0xC6, 0xC7, 0, R },
        {  1, 0x84, 0x85, 0, A }, {  1, 0x88, 0x8B, 0, A },
        {  3, 0xA0, 0xA3, 0, A }, {  4, 0xA4, 0xA7, 0, A }, {  4, 0xAA, 0xAF, 0, A },
        {  5, 0xFC, 0xFD, 0, A }, {  5, 0x99, 0x99, 0, A }, {  6, 0xC9, 0xC9, 0, A }, {  6, 0xC2, 0xC2, 0, A },
        {  7, 0x8C, 0x8C, 0, A }, {  7, 0x8E, 0x8E, 0, A }, {  7, 0x06, 0x07, 0, A }, {  7, 0x0E, 0x0E, 0, A }, {  7, 0x16, 0x17, 0, A }, {  7, 0x1E, 0x1F, 0, A },
        {  7, 0xA0, 0xA1, 1, A }, {  7, 0xA8, 0xA9, 1, A },
        {  8, 0x90, 0x90, 0, A }, {  9, 0xE2, 0xE3, 0, A }, { 10, 0x60, 0x61, 0, A }, { 11, 0xCC, 0xCE, 0, A },
        { 12, 0xC4, 0xC5, 0, A }, { 12, 0xB2, 0xB2, 1, A }, { 12, 0xB4, 0xB5, 1, A },
        { 13, 0xE4, 0xE7, 0, A }, { 13, 0xEC, 0xEF, 0, A }, { 14, 0x8F, 0x8F, 0, A }, { 15, 0xCF, 0xCF, 0, A },
        { 16, 0xCA, 0xCB, 0, A }, { 16, 0x9A, 0x9A, 0, A }, { 16, 0xEA, 0xEA, 0, A }, { 17, 0xC8, 0xC8, 0, A },
        { 18, 0xA8, 0xA9, 0, A }, { 18, 0xB0, 0xBF, 0, A },
        { 19, 0x68, 0x68, 0, A }, { 19, 0x6A, 0x6A, 0, A },
        { 21, 0x40, 0x4F, 0, A }, { 21, 0xFE, 0xFE, 0, A }, { 22, 0x50, 0x5F, 0, A },
        { 23, 0x70, 0x7F, 0, A }, { 23, 0x80, 0x8F, 1, A }, { 23, 0xE8, 0xE9, 0, A }, { 23, 0xEB, 0xEB, 0, A }, { 23, 0xC3, 0xC3, 0, A },
        { 24, 0xFA, 0xFB, 0, A }, { 24, 0x9C, 0x9D, 0, A }, { 24, 0x27, 0x27, 0, A }, { 24, 0x2F, 0x2F, 0, A }, { 24, 0x37, 0x37, 0, A }, { 24, 0x3F, 0x3F, 0, A },
        { 25, 0xC0, 0xC1, 0, A }, { 25, 0xD0, 0xD3, 0, A }, { 26, 0x90, 0x9F, 1, A },
        { 27, 0x86, 0x87, 0, A }, { 27, 0x91, 0x97, 0, A }, { 28, 0x98, 0x98, 0, A }, { 29, 0xF8, 0xF9, 0, A }, { 29, 0xF5, 0xF5, 0, A },
        { 30, 0x8D, 0x8D, 0, A }, { 31, 0xAF, 0xAF, 1, A }, { 31, 0x69, 0x69, 0, A }, { 31, 0x6B, 0x6B, 0, A },
        { 32, 0xB6, 0xB7, 1, A }, { 32, 0xBE, 0xBF, 1, A }, { 33, 0x40, 0x4F, 1, A }, { 35, 0x9E, 0x9F, 0, A }, { 35, 0xD6, 0xD6, 0, A },
        { 37, 0xA3, 0xA3, 1, A }, { 37, 0xAB, 0xAB, 1, A }, { 37, 0xB3, 0xB3, 1, A }, { 37, 0xBA, 0xBB, 1, A }, { 37, 0xC8, 0xCF, 1, A },
        { 38, 0xA4, 0xA5, 1, A }, { 38, 0xAC, 0xAD, 1, A }, { 39, 0xD4, 0xD5, 0, A }, { 40, 0xE0, 0xE1, 0, A }, { 41, 0xBC, 0xBD, 1, A },
        { 42, 0xB0, 0xB1, 1, A }, { 42, 0xC0, 0xC1, 1, A }, { 43, 0x6C, 0x6F, 0, A }, { 44, 0xD7, 0xD7, 0, A }, { 44, 0x63, 0x63, 0, A },
        { 45, 0xA2, 0xA2, 1, A }, { 45, 0x06, 0x06, 1, A }, { 45, 0x08, 0x09, 1, A }, { 45, 0x30, 0x32, 1, A },
        { 46, 0x00, 0x03, 1, A }, { 46, 0x20, 0x23, 1, A }, { 46, 0xAA, 0xAA, 1, A }, { 46, 0xC7, 0xC7, 1, A }, { 46, 0x62, 0x62, 0, A },
        { 46, 0x0B, 0x0B, 1, A }, { 46, 0x34, 0x35, 1, A }, { 46, 0xF4, 0xF4, 0, A }, { 46, 0xB9, 0xB9, 1, A }, { 46, 0xFF, 0xFF, 1, A },
        { 47, 0x2E, 0x2F, 1, A }, { 47, 0x50, 0x50, 1, A },   /* §c2-flags (U)COMIS* · §c2-gpr MOVMSKPS/PD */
        { 47, 0xAE, 0xAE, 1, A }, { 47, 0x6E, 0x6E, 1, A }, { 47, 0x7E, 0x7E, 1, A }, { 47, 0xC4, 0xC5, 1, A }, { 47, 0xD7, 0xD7, 1, A },
        { 48, 0xD8, 0xDF, 0, A }, { 48, 0x9B, 0x9B, 0, A },
        { 49, 0xC3, 0xC3, 1, M },                              /* MOVNTI */
    };
    /* 그룹 — reg 가 꼴을 가른다.  F6/F7: /0 /1 (TEST · /1 = 별칭) = 메모리 꼴 2 · 레지스터 꼴 18 · /2 /3 NOT/NEG = 21 · /4–/7 MUL/IMUL/DIV/IDIV = 34.
     *   FF: /0 /1 INC/DEC = 21 · /2 /4 /6 CALL/JMP/PUSH r/m = 20 · /3 /5 CALL/JMP FAR [m] = 36 · /7 = 없음. */
    static const UINT8 G[3][2][8] = {
        { { 2, 2, 21, 21, 34, 34, 34, 34 }, { 18, 18, 21, 21, 34, 34, 34, 34 } },   /* F6 */
        { { 2, 2, 21, 21, 34, 34, 34, 34 }, { 18, 18, 21, 21, 34, 34, 34, 34 } },   /* F7 */
        { { 21, 21, 20, 36, 20, 36, 20, 0 }, { 21, 21, 20, 36, 20, 36, 20, 0 } },   /* FF */
    };
    for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++)
        for (unsigned o = T[i].lo; o <= T[i].hi; o++)
            for (unsigned m = 0; m < 2u; m++) {
                if ((T[i].md == M && m) || (T[i].md == R && !m)) continue;
                UINT8 *const t = &g_jf_route[T[i].of][m][o];
                if (!*t) *t = T[i].s;
            }
    for (unsigned o = 0; o < 0x40u; o++)                    /* 꼴 1: ALU r/m,r · r,r/m (00–3B, op&7 ≤ 3) · 꼴 18: ALU acc,imm (op&7 = 4·5) */
        for (unsigned m = 0; m < 2u; m++) {
            if ((o & 7u) <= 3u) g_jf_route[0][m][o] = 1u;
            else if ((o & 7u) == 4u || (o & 7u) == 5u) g_jf_route[0][m][o] = 18u;
        }
    for (unsigned m = 0; m < 2u; m++) {
        g_jf_route[0][m][0xF6] = (UINT8)(JF_GRP | 0u); g_jf_route[0][m][0xF7] = (UINT8)(JF_GRP | 1u); g_jf_route[0][m][0xFF] = (UINT8)(JF_GRP | 2u);
    }
    __builtin_memcpy(g_jf_grp, G, sizeof G);
    for (unsigned o = 0; o < 256u; o++) {                    /* 꼴 47: MMX/SSE — 정본 폼 표가 받는 0F 옵코드 (접두 넷 · reg/mem) */
        static const UINT8 pf_[4] = { 0x00u, 0x66u, 0xF3u, 0xF2u };
        BOOLEAN x_, i8_, any = FALSE;
        for (unsigned q = 0; q < 4u && !any; q++)
            any = jit_simd_op_form(pf_[q], (UINT8)o, 0x00u, &x_, &i8_) || jit_simd_op_form(pf_[q], (UINT8)o, 0xC0u, &x_, &i8_);
        if (any) for (unsigned m = 0; m < 2u; m++) if (!g_jf_route[1][m][o]) g_jf_route[1][m][o] = 47u;
    }
}
/* 명령 → 꼴.  `ib[q]` = 옵코드 (접두 뒤) — ModRM 은 0F 면 q+2 · 아니면 q+1 (ModRM 이 없는 옵코드는 두 칸이 같아 무엇을 읽어도 된다). */
static inline UINT8 jf_route(const UINT8 *ib, UINT32 q)
{
    const UINT32 two = (ib[q] == 0x0Fu) ? 1u : 0u;
    if (q + two >= 15u) return 0u;
    const UINT8 o = ib[q + two], mrm = (q + two + 1u < 15u) ? ib[q + two + 1u] : 0u;   /* 15 B 창 밖은 안 읽는다 (그 명령은 어차피 무효) */
    const UINT8 s = g_jf_route[two][(mrm >> 6) == 3u][o];
    return (s & JF_GRP) ? g_jf_grp[s & 3u][(mrm >> 6) == 3u][(mrm >> 3) & 7u] : s;
}
/* 이 옵코드를 맡는 꼴이 (어느 mod · reg 로든) 있나 — §fast-scream */
static BOOLEAN jf_route_any(UINT32 two, UINT8 o)
{
    return (BOOLEAN)(g_jf_route[two][0][o] || g_jf_route[two][1][o]);
}

/* 게스트 레지스터 r 의 값 → ESI (0 확장) — REG 구멍이라 폭 2·4 는 REX 0x40|B 가 남는다 · 폭 1 은 바이트 자리 (REX 없음) */
static void jf_rd_esi(jit_emit_t *e, UINT8 r, UINT8 w)
{
    if (w == 1u) (void)jem_home_esi_tab[0](e, (UINT8)(jf_hr(r, 1u) & 7u));
    else         (void)jem_home_esi_tab[(w == 4u) ? 2u : 1u](e, g_jit_reg_home[r & 7u]);
}
/* EDI → 게스트 레지스터 r (폭 w) — 폭 1 은 바이트 칸을 거친다 (mov [rbp+LET], dil ; mov r8, [rbp+LET]) */
static void jf_wr_edi(jit_emit_t *e, UINT8 r, UINT8 w)
{
    if (w == 1u) (void)jem_wr_edi_b_tab(e, jf_hr(r, 1u));                        /* 바이트 칸을 거친다 */
    else         (void)jem_to_home_tab[1][(w == 2u) ? 1u : 0u](e, g_jit_reg_home[r & 7u]);
}
/* 누산기(고정 자리 — REX 없음) ↔ ESI / EDI */
static void jf_rd_acc_esi(jit_emit_t *e, UINT8 w)
{
    (void)jem_rd_acc_esi_tab[(w == 1u) ? 0u : (w == 2u) ? 1u : 2u](e);
}
static void jf_wr_acc_edi(jit_emit_t *e, UINT8 w)
{
    (void)jem_wr_acc_edi_tab[(w == 1u) ? 0u : (w == 2u) ? 1u : 2u](e);
}

/* 이탈값 — 놓기의 EXIT_K 와 같은 값: k | 출구 사이클 */
static inline UINT32 jf_exit_kv(UINT32 k) { return k | ((g_je_exit_cyc ? g_je_exit_cyc(k, FALSE) : 0u) << JIT_RET_CYC_SHIFT); }
/* 폴트 이탈 (`raise` 갈래) — arm 이면 ◇exit-arm 꼴 (플래그가 산 자리) */
static void jf_raise_exit(jit_emit_t *e, UINT8 vec, INT32 err, UINT32 k, BOOLEAN arm)
{
    (void)jem_raise_exit_tab[arm ? 1u : 0u](e, vec, err, jf_exit_kv(k));
}
/* CPL0 게이트 (PM): cpl = [CPL] & 3 → r · ≠ 0 이면 #GP(0) */
static void jf_cpl0_gate(jit_emit_t *e, UINT32 k, UINT8 r, BOOLEAN arm)
{
    UINT32 s0;
    if (r != JR_R8) jit_strict_die("jf_cpl0_gate", "스크래치가 R8 이 아니다");
    (void)jem_cpl0_test_tab(e, &s0);                                             /* CPL 0 이면 통과 */
    jf_raise_exit(e, 13u, 0, k, arm);
    je_patch_fwd(e, s0);
}
/* 겹 스텁 호출 (bail 꼴): esi = 0 · edi = k · call */
static void jf_bail_call(jit_emit_t *e, UINT32 k, unsigned stub)
{
    (void)jem_bail_call_tab(e, k, (UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(stub, e->homes_live)));
}

/* ══ §fast-gen — 시스템 · x87 · SIMD 꼴의 방출 함수 (jit_fast_gen.inc) 가 자리를 채우는 길 ══
 *   방출 함수는 바이트를 곧장 내고 «여기에 무엇이 있다» 를 `jfd_*` 로 알린다 — 그 자리에서 바로 채운다:
 *   REG 자리표시자 → 집 · k 자리 → k (출구면 사이클 칸) · 블록 사실 (rip · proc 재배치) · 접근 (재료 구멍 · SMC bail · 선형 주소).
 *   재료 구멍: `jfd_acc_mat` (레시피 0 · 9) 이 자리를 열고 · 방출 함수가 정적 재료 (`jem_<파일>_mat_`) 의 주소를 `jfd_mat_desc` 로 넘긴다 —
 *   사실 (폭 · 방향 · 길이) 은 재료 레코드에서 · 접근 헬퍼 (`jf_mat_hole_core` · `jfd_x87_ptr`) 가 바이트를 복사한다. */
typedef struct {
    jit_emit_t *e;
    UINT32 k;
    UINT8 ilen;                                /* 명령 길이 (다음 rip) */
    UINT8 fl;                                  /* 방출 함수의 명령 안 잔류 (`flags_live`) */
    BOOLEAN term;                              /* rip 을 정하는 꼴 (종결자) — SMC bail 없음 · 쓰기는 지연 커밋 */
    UINT8 reg[3];                              /* 피연산자의 게스트 레지스터 색인 */
    const dmodrm_t *rmo[3];                    /* 피연산자의 메모리 EA */
    UINT32 imm0;                               /* x87 · SIMD 꼴의 명령 즉치 (opcode | ModRM …) */
    UINT32 ix_hint;                            /* proc 셸의 세그먼트 «레지스터» 열쇠 */
    UINT8 *prc_to;                             /* proc 호출 (`call rel32`) 의 목표 — 부르는 쪽이 구워 둔다 (sysdesc_sq_s) */
    UINT32 kv;                                 /* 이탈값 = k | 출구 사이클 (`jf_exit_kv`) */
    UINT8 homes;                               /* 1 = 집이 산 채 · 2 = wrap 몸 (접근 동안 집이 죽었다) */
    jlink_acc_t a; UINT8 a_rcp, a_mat, a_open; /* 열린 재료 구멍 (레시피 0 · 9) */
    UINT8 wfa, wfl;                            /* 그 구멍의 첫 접근 사실 (`jfd_mat_desc` 가 재료 레코드에서 정한다) */
    UINT32 mat_at;                             /* 구멍을 연 자리 — 재료는 곧바로 뒤따라야 한다 */
    UINT32 trap_at; UINT8 trap_fl, trap;       /* waiting op 자리 — 적지 않은 꼴은 몸의 머리 */
} jfd_t;
static void jfd_init(jfd_t *R, jit_emit_t *e, UINT32 k, UINT8 ripf, UINT8 homes)
{
    __builtin_memset(R, 0, sizeof *R);
    R->e = e; R->k = k; R->homes = homes; R->fl = 1u; R->term = (BOOLEAN)((ripf & JLINK_RIP_SETS) != 0u); R->ix_hint = 0xFFFFFFFFu;
    R->kv = jf_exit_kv(k);
}
/* x87 · SIMD 명령 즉치 → 폼 (길이 · 저장 · env · 정렬) — 정본 표 (fpu.c) */
static int jfd_x87_form(UINT32 imm, UINT32 *len, BOOLEAN *store, BOOLEAN *env, BOOLEAN *align)
{
    *len = 0; *store = FALSE; *env = FALSE; *align = FALSE;
    if ((UINT8)imm == 0x0Fu) {
        if (!jit_simd_mem_form(0u, (UINT8)(imm >> 8), (UINT8)(imm >> 16), len, store, align)) return 0;
        if ((UINT8)(imm >> 8) == 0xAEu) *env = TRUE;
    } else if ((UINT8)imm == 0x66u || (UINT8)imm == 0xF3u || (UINT8)imm == 0xF2u) {
        if ((UINT8)(imm >> 8) != 0x0Fu) return 0;
        if (!jit_simd_mem_form((UINT8)imm, (UINT8)(imm >> 16), (UINT8)(imm >> 24), len, store, align)) return 0;
    } else if (!jit_x87_mem_form((UINT8)imm, (UINT8)(imm >> 8), len, store)) {
        if (!jit_x87_env_form((UINT8)imm, (UINT8)(imm >> 8), (UINT8)(imm >> 16), len, store)) return 0;
        *env = TRUE;
    }
    return 1;
}
/* x87 · SIMD 메모리 피연산자의 호스트 주소 (레시피 9) — `m` = 재료 (x87 명령 바이트 — 있으면 포인터 뒤에 그 명령까지) */
static int jfd_x87_ptr(jit_emit_t *e, jfd_t *R, const dmodrm_t *rm, UINT8 fl, const jlink_material_t *m)
{
    UINT32 len; BOOLEAN store, env, align;
    if (!rm || !jfd_x87_form(R->imm0, &len, &store, &env, &align)) return 0;
    jea_t J; __builtin_memset(&J, 0, sizeof J);
    J.seg = rm->seg; J.base = rm->base; J.index = rm->index; J.disp = rm->disp; J.a32 = (UINT8)(rm->a32 != 0u); J.shift = rm->shift;
    J.w = (UINT8)(len == 512u ? 0u : len);
    J.base_w  = (J.base  != 0xFFu) ? lop_addr_regw(J.a32) : 0u;
    J.index_w = (J.index != 0xFFu) ? lop_addr_regw(J.a32) : 0u;
    /* ★§sse-mem — 접두 SSE 폼 (66/F3/F2) 도 잔류 렌더된 자리 (`homes == 1` — 빠른 메모리 꼴 sp1) 면 keep: 포인터를 집을 안 깨고 RSI 로 */
    const UINT8 i0_ = (UINT8)R->imm0;
    const BOOLEAN keep = !env && ((i0_ >= 0xD8u && i0_ <= 0xDFu) || i0_ == 0x0Fu
                                  || (R->homes == 1u && (i0_ == 0x66u || i0_ == 0xF3u || i0_ == 0xF2u)));
    jl_win_begin(m ? 2u : 0u, m ? R->wfa : 0u, m ? R->wfl : 0u);
    return jl_win_end(jit_emit_x87_ptr(e, &J, R->k, &fl, (UINT8)((store ? 1u : 0u) | (env ? 2u : 0u) | (align ? 4u : 0u) | (keep ? 8u : 0u)), m) ? 1 : 0);
}
/* 재료가 뒤따르는 접근 (레시피 0 · 9) — 자리를 열어 둔다 · 재료는 `jfd_mat_desc` 가 받는다 */
static int jfd_acc_mat(jit_emit_t *e, jfd_t *R, UINT8 recipe, UINT8 mat, const jlink_acc_t *a)
{
    if (R->a_open || mat >= 3u || !R->rmo[mat]) return 0;
    if (recipe == 0u) { if (!(a->memf & JIT_MEMF_RES)) return 0; }
    else if (recipe != 9u) return 0;
    if (a->from_hr != JLINK_NO_HR && a->to_hr != JLINK_NO_HR && a->from_hr != a->to_hr) je_mov_rr64(e, a->to_hr, a->from_hr);
    R->a = *a; R->a_rcp = recipe; R->a_mat = mat; R->a_open = 1u; R->wfa = 0u; R->wfl = 0u; R->mat_at = e->len;
    return !e->overflow;
}
/* 그 자리에서 내는 접근 — 2 SMC 지연 bail · 5 EA 오프셋 → RDI|RSI · 9 x87/SIMD 주소 (재료 없음) · 12 x87 되쓰기 · 13 선형 주소 */
static int jfd_acc(jit_emit_t *e, jfd_t *R, UINT8 recipe, UINT8 mat, const jlink_acc_t *a)
{
    if (R->a_open || mat >= 3u) return 0;
    if (a->from_hr != JLINK_NO_HR && a->to_hr != JLINK_NO_HR && a->from_hr != a->to_hr) je_mov_rr64(e, a->to_hr, a->from_hr);
    const UINT8 hl0 = e->homes_live;
    if (R->homes == 2u) e->homes_live = 0u;                                  /* wrap 몸 — 그 사이 집은 죽었다 */
    int r = 0;
    const dmodrm_t *rm = R->rmo[mat];
    if (recipe == 2u) {                                                      /* 종결자는 안 나간다 (꼬리가 표지를 지운다) */
        if (!R->term) {
            if (a->fl_at) jb_bail_if_selfmod_live(e, R->k);
            else          je_bail_if_selfmod(e, R->k, (UINT64)(UINTN)&g_selfmod_hit);
        }
        r = 1;
    } else if (recipe == 5u && a->hr == JR_RDI) {                            /* EA 오프셋 (FDP) — 집에서 · 플래그 중립 */
        if (rm && e->homes_live && rm->shift <= 3u) {
            const UINT8 hb = (rm->base  != 0xFFu) ? (rm->base  < 8u ? g_jit_reg_home[rm->base]  : 0xFEu) : JR_NONE;
            const UINT8 hi = (rm->index != 0xFFu) ? (rm->index < 8u ? g_jit_reg_home[rm->index] : 0xFEu) : JR_NONE;
            if (hb != 0xFEu && hi != 0xFEu) {                                  /* lea|mov RSI|RDI [; movzx] */
                (void)jem_ea_lea_to_tab[(a->to_hr == JR_RSI) ? 0u : 1u][hb != JR_NONE][hi != JR_NONE]
                    [(rm->disp >= -128 && rm->disp <= 127) ? 1u : 0u][(hb != JR_NONE && hb >= 8u) || (hi != JR_NONE && hi >= 8u)]
                    [rm->a32 ? 1u : 0u](e, rm->base, rm->index, rm->shift, rm->disp);
                r = 1;
            }
        }
    } else if (recipe == 9u) {
        r = jfd_x87_ptr(e, R, rm, a->fl_at, (const jlink_material_t *)0);
    } else if (recipe == 12u) {                                              /* 걸친 저장의 되쓰기 예약이 있을 때만 공용 스텁 (플래그 불변) */
        UINT32 len; BOOLEAN store, env, align;
        extern UINT32 g_x87_wb_len;
        if (jfd_x87_form(R->imm0, &len, &store, &env, &align) && !env) {
            r = 1;
            if (store) {
                if (!e->homes_live) r = 0;
                else {
                    UINT32 skip, ok;                                     /* 예약 없으면 skip · 자기 수정 없으면 ok · 아니면 떠난다 */
                    (void)jem_x87wb_head_tab(e, (UINT64)(UINTN)&g_x87_wb_len, (UINT64)(UINTN)g_jit_x87_wb_stub,
                                             (UINT64)(UINTN)&g_selfmod_hit, &skip, &ok);
                    if (a->fl_at) jb_flags_merge(e);
                    je_exit_value(e, R->k);
                    je_exit_to_c(e, TRUE);
                    je_patch_fwd8(e, ok);
                    je_patch_fwd8(e, skip);
                    (void)jem_rcx_rdi_tab(e);
                }
            }
        }
    } else if (recipe == 13u) {                                              /* 선형 주소 → hr (INVLPG) — 접근 · 한계 검사 없음 · 플래그 중립 */
        const UINT8 sc = e->homes_live ? JR_RDI : JR_RAX;
        if (rm && a->hr != sc && a->hr != JR_RCX && rm->seg <= 5u && rm->shift <= 3u) {
            const UINT8 a32 = (UINT8)(rm->a32 != 0u), rw = lop_addr_regw(a32);
            r = 1;
            if (e->homes_live) {
                const UINT8 hb = (rm->base  != 0xFFu) ? (rm->base  < 8u ? g_jit_reg_home[rm->base]  : 0xFEu) : JR_NONE;
                const UINT8 hi = (rm->index != 0xFFu) ? (rm->index < 8u ? g_jit_reg_home[rm->index] : 0xFEu) : JR_NONE;
                if (hb == 0xFEu || hi == 0xFEu) r = 0;
                else (void)jem_ea_lea_to_tab[1][hb != JR_NONE][hi != JR_NONE]                       /* sc = RDI */
                    [(rm->disp >= -128 && rm->disp <= 127) ? 1u : 0u][(hb != JR_NONE && hb >= 8u) || (hi != JR_NONE && hi >= 8u)]
                    [a32](e, rm->base, rm->index, rm->shift, rm->disp);
            } else { g_imp_dsp_offblk = 1u;   /* §disp-patch — 손 LEA 가 굽는 변위 사본은 자리표에 없다 */
                     jit_emit_lea_ea_f(e, rm->base, rw, rm->index, rw, rm->shift, rm->disp, a32); }
            if (r)                                                              /* hr = seg.base + sc */
                (void)jem_lin_seg_tab[(sc == JR_RDI) ? 1u : 0u](e, a->hr,
                    (INT32)((int)offsetof(jit_cpu_t, seg) + (int)rm->seg * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base)));
        }
    }
    e->homes_live = hl0;
    return r && !e->overflow;
}
/* 재료 서술자의 판정 · 사실 — 구멍이 요구하는 종류 (읽기 · 저장 · RMW · x87) 와 폭을 첫 명령 (· 잇따른 읽기) 이 덮는가 ·
 *   값 레지스터가 스크래치가 아닌가.  사실 = 첫 명령의 것 (wfa = 폭 | 종류 | REGBAD · wfl = 첫 명령 길이 | 값 레지스터 · x87 = SELF · 0).
 *   `fl` 비트 0 = 재료가 게스트 플래그를 세운다 (JF_FL) · 비트 1 = 지연 쓰기 (JF_DEFER). */
static int jfd_mat_facts(const jfd_t *R, const jlink_material_t *m, UINT8 fl, UINT8 *wfa, UINT8 *wfl)
{
    if (!m->ni || !m->len || m->len > JLINK_MAT_MAX) return 0;
    if (R->a_rcp == 9u) {
        if (m->ni != 1u || m->f[0].fk != JE_WFA_SELF) return 0;
    } else {
        const UINT8 mf = R->a.memf, mw = R->a.w;
        const UINT8 need = (mf & JIT_MEMF_RMW) ? (UINT8)(JE_WFA_RD | JE_WFA_WR) : (mf & JIT_MEMF_STORE) ? (UINT8)JE_WFA_WR : (UINT8)JE_WFA_RD;
        unsigned sum = 0;
        for (unsigned i = 0; i < m->ni; i++) {
            const jmat_fact_t *n = &m->f[i];
            if (!n->fk || n->fk == JE_WFA_SELF || n->fbad) return 0;
            if (i == 0u) { if ((n->fk & need) != need || (need == JE_WFA_RD && n->fk != JE_WFA_RD) || n->fw > mw) return 0; }
            else if (need != JE_WFA_RD || n->fk != JE_WFA_RD || sum + n->fw > mw) return 0;   /* 잇따른 읽기 (먼 포인터) */
            sum += n->fw;
        }
        if (sum != mw) return 0;
    }
    *wfa = jmat_wfa1(m);
    *wfl = (UINT8)(jmat_wfl1(m) | ((fl & 1u) ? JF_FL : 0u) | ((fl & 2u) ? JF_DEFER : 0u));
    return 1;
}
/* 재료 서술자를 열린 구멍에 넘긴다 — 접근 헬퍼가 놓는다 (빠른 길 · 착지 사본).  x87 이면 재료 머리의 트랩 자리를 놓인 곳으로 옮긴다. */
static int jfd_mat_desc(jit_emit_t *e, jfd_t *R, const jlink_material_t *m, UINT8 fl)
{
    if (!R->a_open || e->len != R->mat_at || !jfd_mat_facts(R, m, fl, &R->wfa, &R->wfl)) return 0;
    R->a_open = 0u;
    const UINT32 m0 = R->mat_at;
    const jlink_acc_t *a = &R->a;
    const UINT8 hl0 = e->homes_live;
    if (R->homes == 2u) e->homes_live = 0u;
    int r;
    if (R->a_rcp == 9u) {
        g_jl_trap_site = 0xFFFFFFFFu;
        r = jfd_x87_ptr(e, R, R->rmo[R->a_mat], a->fl_at, m);
        if (r && R->trap && R->trap_at >= m0 && R->trap_at < m0 + m->len) {    /* 재료 머리의 트랩 자리 = 접근 헬퍼가 놓은 곳 */
            if (g_jl_trap_site == 0xFFFFFFFFu) r = 0; else R->trap_at = g_jl_trap_site;
        }
    } else r = jf_mat_hole_core(e, m, R->rmo[R->a_mat], R->k, a->memf, a->w, R->wfa, R->wfl, (const jf_msite_t *)0,
                                a->fl_at, a->add_hr, R->term);
    e->homes_live = hl0;
    return r;
}
/* 방출 함수를 부른 뒤 — 잔류 · 명령 판정 (rip 끝) · waiting op 자리 */
static int jfd_finish(jit_emit_t *e, jfd_t *R, UINT8 *flags_live, int rc, UINT8 ripf, UINT8 fp_eff, UINT8 fp_trap)
{
    if (e->overflow) g_xs.jf_short = TRUE;
    if (rc != 1 || e->overflow) return 0;
    if (fp_trap && e->fps_n) {
        if (e->host_stack) return 0;
        if (*e->fps_n >= JIT_FPS_MAX) { g_xs.jf_short = TRUE; return 0; }   /* 표가 찼다 — 이 명령 «앞» 에서 블록을 끊는다 (다음 블록이 받는다 · prc 와 같다) */
        jit_fpsite_t *f = &g_fps[*e->fps_n];
        f->off = (UINT16)R->trap_at; f->xmem = 0u; f->xwf = 0u; f->xlen = 0u; f->xp = 0u;
        if (g_x87w.on && g_x87w.site == R->trap_at) { f->xmem = 1u; f->xwf = g_x87w.wf; f->xlen = g_x87w.len; f->xp = g_x87w.p; }
        g_x87w.on = FALSE;
        f->k = (UINT16)R->k; f->live = R->trap_fl ? 1u : 0u; f->homes = (R->homes == 1u && e->homes_live) ? 1u : 0u;
        (*e->fps_n)++;
    }
    *flags_live = 1u;
    if (e->fpu_live) *e->fpu_live = (fp_eff == JLINK_FPE_LIVE) ? 1u : (fp_eff == JLINK_FPE_DEAD) ? 0u : *e->fpu_live;
    if (e->fx) {
        if (ripf & JLINK_RIP_SETS) e->fx->ends_branch = 1u;
        else if (!(ripf & (JLINK_RIP_DONE | JLINK_RIP_AGAIN))) e->fx->ends_soft = 1u;
    }
    return 1;
}

#include "jit_fast_gen.inc"

/* #UD 꼴 (`flow_ud`) — UD0/UD1/UD2 · MOV CS,r/m · x87 예약 인코딩.  rip 은 이 명령에 남는다 · 디코더 판정 no_chain */
static int jf_ud(jit_emit_t *e, UINT8 *flags_live, UINT32 k, UINT8 wv, UINT32 ilen)
{
    jfd_t R; UINT8 sl_[3] = { 0, 0, 0 }; UINT32 im_[3] = { 0, 0, 0 };
    const unsigned i = jfg_flow_ud_index(wv);
    jfd_init(&R, e, k, jfg_flow_ud_ripf[i], jfg_flow_ud_homes[i]); R.ilen = (UINT8)ilen;
    jed_fp_bridge(e, flags_live, jfg_flow_ud_fp_req[i], k);
    const int ok = jfd_finish(e, &R, flags_live, jfg_flow_ud_tab[i](e, &R, sl_, im_), jfg_flow_ud_ripf[i], jfg_flow_ud_fp_eff[i], jfg_flow_ud_fp_trap[i]);
    if (ok && e->fx) e->fx->no_chain = 1u;
    return ok;
}

/* far RETF/CALL/JMP — 겹 꼴 (`flow_retf` · `flow_fard` · `flow_fari`): 리얼·V86 의 32 비트 오퍼랜드 폼 (proc 셸은 16 비트만).
 *   즉치: RETF = adj | ilen<<16 | (CA)<<24 · 직접 = off · sel | ilen<<16 · 간접 = ilen + 먼 포인터 자리 (폭 w+2). */
static int jf_far_flow(jit_emit_t *e, UINT8 *flags_live, UINT32 k, UINT8 op, UINT8 wv, UINT32 ilen, UINT32 imm0, UINT32 imm1, const dmodrm_t *rmo, BOOLEAN call)
{
    jfd_t R; UINT8 sl_[3] = { 0, 0, 0 }; UINT32 im_[3] = { imm0, imm1, 0 };
    const UINT32 next = g_xlate_rip + (UINT32)g_xlate_cum[k] + ilen;
    int ok;
#define JFF(M, I) do { const unsigned i = (I); jfd_init(&R, e, k, jfg_##M##_ripf[i], jfg_##M##_homes[i]); R.ilen = (UINT8)ilen; R.rmo[1] = rmo; \
                       jed_fp_bridge(e, flags_live, jfg_##M##_fp_req[i], k); R.trap_at = e->len; \
                       ok = jfd_finish(e, &R, flags_live, jfg_##M##_tab[i](e, &R, sl_, im_, next), jfg_##M##_ripf[i], jfg_##M##_fp_eff[i], jfg_##M##_fp_trap[i]); } while (0)
    if (rmo) { if (call) JFF(flow_fari_callf, jfg_flow_fari_index(wv, LOP_IMM, LOP_MEM, TRUE)); else JFF(flow_fari_jmpf, jfg_flow_fari_index(wv, LOP_IMM, LOP_MEM, TRUE)); }
    else if (op == 0xCBu || op == 0xCAu) JFF(flow_retf_retf, jfg_flow_retf_index(wv, LOP_IMM, TRUE));
    else if (op == 0x9Au) JFF(flow_fard_callf, jfg_flow_fard_index(wv, LOP_IMM, LOP_IMM, TRUE));
    else JFF(flow_fard_jmpf, jfg_flow_fard_index(wv, LOP_IMM, LOP_IMM, TRUE));
#undef JFF
    return ok;
}

/* ★§fast-scream — 첫 꼴 표에 있는 옵코드(직접 방출기가 맡는다)의 «유효한» 인코딩(디코더가 받는다)을 못 냈다: 그 명령은
 *   블록 끝 → VM 으로 간다 — 이관 누락이나 회귀다.  옵코드마다 처음 한 번 — 로그 한 줄 + 출력 경보음 2 초 (사람이 알아채게) ·
 *   검증 판(test-mode · markverify)은 얼린다 (캠페인이 실패로 센다).  무효 인코딩(C7 /4 류)은 디코더가 거절하므로 세지 않는다. */
static void jf_scream(const UINT8 *ib, UINT8 mode)
{
    static UINT8 seen_[512];
    UINT32 q = 0;
    while (q < 14u && (ib[q] == 0x66u || ib[q] == 0x67u || ib[q] == 0xF0u || ib[q] == 0xF2u || ib[q] == 0xF3u || ib[q] == 0x26u
                       || ib[q] == 0x2Eu || ib[q] == 0x36u || ib[q] == 0x3Eu || ib[q] == 0x64u || ib[q] == 0x65u)) q++;
    const BOOLEAN two = (ib[q] == 0x0Fu);
    const unsigned key = two ? 256u + ib[q + 1u] : ib[q];
    if (!jf_route_any(two, two ? ib[q + 1u] : ib[q]) || seen_[key]) return;
    idec_t d_;
    if (!jit_decode(ib, mode, &d_)) return;
    seen_[key] = 1u;
    serial_printf("[jit] ★★§fast-scream: 직접 방출기가 맡은 옵코드 %x 의 유효한 인코딩을 못 냈다 (→ VM) — 명령 %02x %02x %02x %02x %02x %02x 모드 %x\n",
                  (UINT64)key, (UINT64)ib[0], (UINT64)ib[1], (UINT64)ib[2], (UINT64)ib[3], (UINT64)ib[4], (UINT64)ib[5], (UINT64)mode);
    audio_alarm(2000u);
    if (g_jit_shell_poison) jit_strict_die("§fast-scream", "직접 방출기가 맡은 옵코드를 못 냈다 — 검증 판은 얼린다");
}

/* ★§cpu-simd — 0F 맵의 SIMD 명령 하나가 요구하는 부품 기능 (cpuid.h CPUF_*) · 0 = SIMD 가 아니거나 판정 안 함.
 *   `o2` = 0F 다음 바이트 · `pfx` = 필수 접두 (0 · 0x66 · 0xF3 · 0xF2 — F2/F3 이 66 을 이긴다) · `modrm` = 그 다음 바이트.
 *   근거 = Intel SDM 옵코드 맵 (부록 A) 의 MMX/SSE/SSE2/SSE3 열.  ★판정 안 하는 것 (→ 0 · 지금처럼 실행):
 *   0F 18-1F 힌트 NOP (PII 에서의 동작이 문서마다 다름) · MMX 옵코드에 붙은 정의 없는 F2/F3 · 0F 0D/0F 0F (AMD) ·
 *   F3 0F B8/BC/BD (POPCNT · TZCNT/LZCNT — 옛 부품에선 BSF/BSR 이라 #UD 가 답이 아니다 · 별건). */
static UINT32 jf_simd_need(UINT8 o2, UINT8 pfx, UINT8 modrm)
{
    const UINT8 reg = (UINT8)((modrm >> 3) & 7u), mem = (UINT8)((modrm >> 6) != 3u);
    if (o2 == 0x38u || o2 == 0x3Au) return CPUF_SSSE3P;
    if (o2 == 0x01u) return (modrm == 0xC8u || modrm == 0xC9u) ? CPUF_SSE3 : 0;           /* MONITOR · MWAIT */
    if (o2 == 0xAEu) {
        if (mem) {
            if (pfx) return 0;
            if (reg <= 1u) return CPUF_FXSR;                                               /* FXSAVE · FXRSTOR */
            if (reg <= 3u) return CPUF_SSE;                                                /* LDMXCSR · STMXCSR */
            if (reg == 7u) return CPUF_CLFSH;                                              /* CLFLUSH */
            return CPUF_SSSE3P;                                                            /* XSAVE 계열 */
        }
        if (pfx) return CPUF_SSSE3P;                                                       /* F3 RD/WRFSBASE … */
        if (reg == 5u || reg == 6u) return CPUF_SSE2;                                      /* LFENCE · MFENCE */
        if (reg == 7u) return CPUF_SSE;                                                    /* SFENCE */
        return 0;
    }
    if (o2 == 0xC3u) return (!pfx && mem) ? CPUF_SSE2 : 0;                                 /* MOVNTI */
    /* SSE3 */
    if ((o2 == 0x7Cu || o2 == 0x7Du || o2 == 0xD0u) && (pfx == 0x66u || pfx == 0xF2u)) return CPUF_SSE3;
    if (o2 == 0xF0u && pfx == 0xF2u) return CPUF_SSE3;                                     /* LDDQU */
    if (o2 == 0x12u && (pfx == 0xF2u || pfx == 0xF3u)) return CPUF_SSE3;                   /* MOVDDUP · MOVSLDUP */
    if (o2 == 0x16u && pfx == 0xF3u) return CPUF_SSE3;                                     /* MOVSHDUP */
    /* 부동소수 SSE/SSE2: 10-17 · 28-2F · 50-5F · C2 · C6 */
    if ((o2 >= 0x10u && o2 <= 0x17u) || (o2 >= 0x28u && o2 <= 0x2Fu) || (o2 >= 0x50u && o2 <= 0x5Fu) || o2 == 0xC2u || o2 == 0xC6u) {
        if (pfx == 0x66u || pfx == 0xF2u) return CPUF_SSE2;
        if (o2 == 0x5Au || o2 == 0x5Bu) return CPUF_SSE2;                                  /* CVTPS2PD · CVTDQ2PS · F3 CVTSS2SD · CVTTPS2DQ */
        return CPUF_SSE;
    }
    /* 정수 SIMD: 60-7F · C4-C5 · D0-FF (mm 또는 66 → xmm) */
    const BOOLEAN mmx = (BOOLEAN)((o2 >= 0x60u && o2 <= 0x6Bu) || o2 == 0x6Eu || o2 == 0x6Fu || (o2 >= 0x71u && o2 <= 0x77u) ||
        o2 == 0x7Eu || o2 == 0x7Fu || (o2 >= 0xD1u && o2 <= 0xD3u) || o2 == 0xD5u || o2 == 0xD8u || o2 == 0xD9u || (o2 >= 0xDBu && o2 <= 0xDDu) ||
        o2 == 0xDFu || o2 == 0xE1u || o2 == 0xE2u || o2 == 0xE5u || o2 == 0xE8u || o2 == 0xE9u || (o2 >= 0xEBu && o2 <= 0xEDu) || o2 == 0xEFu ||
        (o2 >= 0xF1u && o2 <= 0xF3u) || o2 == 0xF5u || (o2 >= 0xF8u && o2 <= 0xFAu) || (o2 >= 0xFCu && o2 <= 0xFEu));
    const BOOLEAN isse = (BOOLEAN)(o2 == 0x70u || o2 == 0xC4u || o2 == 0xC5u || o2 == 0xD7u || o2 == 0xDAu || o2 == 0xDEu || o2 == 0xE0u ||
        o2 == 0xE3u || o2 == 0xE4u || o2 == 0xE7u || o2 == 0xEAu || o2 == 0xEEu || o2 == 0xF6u || o2 == 0xF7u);
    const BOOLEAN sse2 = (BOOLEAN)(o2 == 0xD4u || o2 == 0xF4u || o2 == 0xFBu || o2 == 0x6Cu || o2 == 0x6Du || o2 == 0xD6u || o2 == 0xE6u);
    if (!mmx && !isse && !sse2) return 0;
    if (pfx == 0x66u) return (o2 == 0x77u) ? CPUF_MMX : CPUF_SSE2;                         /* xmm 정수 */
    if (pfx == 0xF3u) return (o2 == 0x6Fu || o2 == 0x7Fu || o2 == 0x7Eu || o2 == 0x70u || o2 == 0xD6u || o2 == 0xE6u) ? CPUF_SSE2 : 0;
    if (pfx == 0xF2u) return (o2 == 0x70u || o2 == 0xD6u || o2 == 0xE6u) ? CPUF_SSE2 : 0;
    if (sse2) return (o2 == 0xD6u || o2 == 0xE6u || o2 == 0x6Cu || o2 == 0x6Du) ? 0 : CPUF_SSE2;   /* 무접두 D6/E6/6C/6D = 정의 없음 */
    return isse ? CPUF_SSE : CPUF_MMX;
}

/* ★§cpu-part — 이 부품(cpu_model)에 없는 명령인가.  0 = 있다 · 아니면 #UD 의 ilen (ModRM 까지 — rip 은 명령에 남는다).
 *   `p` = 주 옵코드 바로 뒤.  ★번역 시점 결정이다: 한 판의 부품은 고정이라 런타임 비용이 0 이고, 거절(→ VM)이 아니라
 *   «합성» 이라 하드웨어(HV)가 대신 실행해 버리는 길도 없다.  표 = 486DX2 에 없는 것 (docs/device/DESIGN-486-CLASS.md §5) —
 *   ★§cpu-simd (Q7 · 11-28 사용자): PII·PPro 도 이제 CPUF_P6 — FXSR·SSE 이후가 #UD 다 (예전엔 CPUF_ALL 이라 늘 0). */
static UINT32 jf_cpu_absent(const UINT8 *ib, UINT32 p, UINT32 feat, UINT8 pfx)
{
    const UINT8 op = ib[p - 1u];
    if (op == 0x0Fu) {
        if (p + 1u >= 15u) return 0;
        const UINT8 o2 = ib[p], reg = (UINT8)((ib[p + 1u] >> 3) & 7u);
        {   const UINT32 need = jf_simd_need(o2, pfx, ib[p + 1u]);                       /* §cpu-simd */
            if (need && !(feat & need))
                return (o2 == 0x77u) ? p + 1u : (o2 == 0x38u || o2 == 0x3Au) ? (p + 2u < 15u ? p + 3u : 0) : p + 2u; }
        if (o2 == 0xA2u && !(feat & CPUF_CPUID)) return p + 1u;                          /* CPUID           */
        if (o2 == 0x31u && !(feat & CPUF_TSC))   return p + 1u;                          /* RDTSC           */
        if ((o2 == 0x30u || o2 == 0x32u) && !(feat & CPUF_MSR)) return p + 1u;           /* WRMSR · RDMSR   */
        if (o2 == 0x33u && !(feat & CPUF_RDPMC)) return p + 1u;                          /* RDPMC           */
        if ((o2 == 0x34u || o2 == 0x35u) && !(feat & CPUF_SEP)) return p + 1u;           /* SYSENTER/EXIT   */
        if (o2 >= 0x40u && o2 <= 0x4Fu && !(feat & CPUF_CMOV)) return p + 2u;            /* CMOVcc          */
        if (o2 == 0x1Fu && !(feat & CPUF_CMOV)) return p + 2u;                            /* NOP r/m (NOPL) — P6 세대 (CMOV 와 같은 부품부터) */
        if ((o2 == 0x20u || o2 == 0x22u) && reg == 4u && !(feat & CPUF_CR4)) return p + 2u;   /* MOV r,CR4 · CR4,r */
        if (o2 == 0xC7u && reg == 1u && !(feat & CPUF_CX8)) return p + 2u;               /* CMPXCHG8B       */
        return 0;
    }
    if ((op == 0xDBu || op == 0xDDu || op == 0xDFu) && !(feat & CPUF_SSE3) &&
        (ib[p] >> 6) != 3u && ((ib[p] >> 3) & 7u) == 1u) return p + 1u;                  /* FISTTP (SSE3) */
    if ((op == 0xDAu || op == 0xDBu || op == 0xDFu) && !(feat & CPUF_CMOV)) {
        const UINT8 m = ib[p];
        if (m < 0xC0u) return 0;
        if ((op == 0xDAu || op == 0xDBu) && m <= 0xDFu) return p + 1u;                   /* FCMOVcc         */
        if ((op == 0xDBu || op == 0xDFu) && m >= 0xE8u && m <= 0xF7u) return p + 1u;     /* F(U)COMI(P)     */
    }
    return 0;
}

static int jit_fast(const UINT8 *ib, const jpre_t *pre, UINT8 mode, jit_emit_t *e, UINT8 *flags_live, UINT32 k, UINT32 blk_pg)
{
    g_xs.jf_short = FALSE;
    if (__builtin_expect(!g_jf_built, 0)) { jf_route_build(); g_jf_built = TRUE; }
    if (!e->homes_live || !*flags_live || e->host_stack) jit_strict_die("§fast", "명령 경계에서 집·잔류 플래그가 죽었거나 호스트 스택이 열렸다");
    UINT32 p = pre->p;                                        /* 접두 — 번역 고리가 훑었다 (§pre-walk) */
    if (p >= 15u) return 0;
    const BOOLEAN opsz = (BOOLEAN)pre->opsz, adrsz = (BOOLEAN)pre->adrsz, rep = (BOOLEAN)pre->rep, repne = (BOOLEAN)pre->repne;
    const int seg_ovr = pre->seg;
    const UINT8 op = ib[p++];
    const BOOLEAN str_op = (BOOLEAN)((op >= 0xA4u && op <= 0xAFu && op != 0xA8u && op != 0xA9u) || (op >= 0x6Cu && op <= 0x6Fu));
    if (rep && op == 0x90u) { if (e->fx) e->fx->opens_window = 1u; return (int)p; }   /* PAUSE — 아무것도 안 낸다 · 창을 연다 (디코더의 사실) */
    /* F2/F3 on a non-string, non-0F instruction does nothing on the CPU (and the
     * decoder ignores it): the instruction is placed as if unprefixed.  This used
     * to decline it, which sent every such instruction to the VM — and rang
     * §fast-scream: `F3 00 00` (REP ADD [EAX],AL) in 대항해시대Ⅳ PK, 2026-10-30.
     * `rep` below is read only by the string forms and by 0F (mandatory prefix). */
    (void)str_op;
    const BOOLEAN op32 = (BOOLEAN)(((mode & 1u) != 0u) ^ opsz);
    const BOOLEAN ad32 = (BOOLEAN)(((mode & 1u) != 0u) ^ adrsz);
    const UINT8 wv = op32 ? 4u : 2u;
    {   static UINT32 feat_ = 0xFFFFFFFFu, feat_got_ = 0;   /* 부품은 판 안에서 안 바뀐다 */
        if (!feat_got_) { feat_ = cpuid_features(); feat_got_ = 1u; }
        if (feat_ != CPUF_ALL && p < 15u) {
            const UINT32 ul = jf_cpu_absent(ib, p, feat_, pre->repne ? 0xF2u : pre->rep ? 0xF3u : pre->opsz ? 0x66u : 0u);
            if (ul) return jf_ud(e, flags_live, k, wv, ul) ? (int)ul : 0;
        }
    }
    /* ★§c2-nop — PREFETCHh (0F 18 mem) · LFENCE/MFENCE/SFENCE (0F AE E8-EF/F0-F7/F8-FF): 게스트가 볼 효과가 없다.  PREFETCH 는
     *   폴트도 안 낸다 (SDM) · 펜스는 CR0.EM/TS 와 무관하다 · 부품에 없으면 위 §cpu-part 가 이미 #UD 로 냈다.  단일 vCPU 이고 장치는
     *   그 자리에서 동기로 돌아 순서를 따로 낼 일이 없다 → 아무것도 안 내고 길이만 준다 (PAUSE 와 같은 꼴).  예전엔 VM 잎이었다. */
    if (op == 0x0Fu && p + 1u < 15u) {
        const UINT8 o2n = ib[p], mn = ib[p + 1u];
        if (o2n == 0x18u && (mn >> 6) != 3u) {
            UINT32 p2n = p + 1u; dmodrm_t rmn; UINT8 rgn = 0;
            if (decode_modrm(ib, &p2n, ad32, seg_ovr, 1u, &rmn, &rgn) && p2n <= 15u) return (int)p2n;
        }
        if (o2n == 0xAEu && !rep && !repne && (mn >> 6) == 3u && ((mn >> 3) & 7u) >= 5u) return (int)(p + 2u);
        /* §c2-nopl — NOP r/m (0F 1F /n · 컴파일러의 여러 바이트 NOP `0F 1F 40 00` · `66 66 66 0F 1F 84 00 …`): 메모리 꼴도 접근·폴트가
         *   없다 (SDM NOP) · 부품에 없으면 위 §cpu-part 가 #UD.  예전엔 꼴이 없어 VM 잎 — XP xp-pv (Bochs VBE) 판의 링 0 자리 두 곳
         *   (8:bf9d6494 · 8:f88872dc) 에서 jit-gap 폭풍 (12-15 · 각 18 662 번 · 8 bpp 게임 중). */
        if (o2n == 0x1Fu) {
            UINT32 p2n = p + 1u; dmodrm_t rmn; UINT8 rgn = 0;
            if (decode_modrm(ib, &p2n, ad32, seg_ovr, 1u, &rmn, &rgn) && p2n <= 15u) return (int)p2n;
        }
    }
    /* FF /7 · FE /2–/7 — 그룹에 없는 인코딩: 실리콘은 #UD 다.  Zydis 도 거부해 VM 리프로 갔고, 다음 명령 주소가 없어 리프가 안
     * 묶여 게스트의 #UD 반복이 안전망 신호(100 ms)까지 VM 에 머물렀다 (빈 디스크 뒤 FAT 표 `F0 FF FF`).  ilen 은 ModRM 까지만:
     * rip 은 이 명령에 남고 블록은 여기서 끝난다.  디코드 실패 «전부» 를 #UD 로 치지 않는다 — Zydis 가 모르는 유효 명령은 VM 이 받아야 한다. */
    if (p < 15u && ((ib[p - 1u] == 0xFFu && ((ib[p] >> 3) & 7u) == 7u) || (ib[p - 1u] == 0xFEu && ((ib[p] >> 3) & 7u) >= 2u)))
        return jf_ud(e, flags_live, k, wv, p + 1u) ? (int)(p + 1u) : 0;
    /* §les-reg-ud — LES/LDS (C4/C5) · LSS/LFS/LGS (0F B2/B4/B5) 의 레지스터 폼 (mod = 11): 먼 포인터가 메모리에 없어 #UD
     * (우리 게스트 부품엔 AVX 가 없어 C4/C5 가 VEX 로 읽히는 모드가 없다 · 리얼/V86 에선 AVX 부품도 늘 LES/LDS).  XP 의 V86 BIOS
     * 호출이 `C4 C4 xx` (BOP) 를 돌아오는 덫으로 쓴다 → Zydis 무효 → VM 리프 → 하이퍼바이저 없는 판 (§soft) 은 JIT 틈으로 멈췄다. */
    if (p < 15u && (ib[p - 1u] == 0xC4u || ib[p - 1u] == 0xC5u) && (ib[p] >> 6) == 3u)
        return jf_ud(e, flags_live, k, wv, p + 1u) ? (int)(p + 1u) : 0;
    if (p + 1u < 15u && ib[p - 1u] == 0x0Fu && (ib[p] == 0xB2u || ib[p] == 0xB4u || ib[p] == 0xB5u) && (ib[p + 1u] >> 6) == 3u)
        return jf_ud(e, flags_live, k, wv, p + 2u) ? (int)(p + 2u) : 0;
    {   const UINT8 s_ = jf_route(ib, p - 1u);   /* §jf-route — 이 명령을 맡는 꼴 (하나) — 거절하면 0 */
        switch (s_) {
        case 1: goto L_f1; case 2: goto L_f2; case 3: goto L_f3; case 4: goto L_f4; case 5: goto L_f5; case 6: goto L_f6; case 7: goto L_f7; case 8: goto L_f8; case 9: goto L_f9; case 10: goto L_f10; case 11: goto L_f11; case 12: goto L_f12; case 13: goto L_f13; case 14: goto L_f14; case 15: goto L_f15; case 16: goto L_f16;
        case 17: goto L_f17; case 18: goto L_f18; case 19: goto L_f19; case 20: goto L_f20; case 21: goto L_f21; case 22: goto L_f22; case 23: goto L_f23; case 24: goto L_f24; case 25: goto L_f25; case 26: goto L_f26; case 27: goto L_f27; case 28: goto L_f28; case 29: goto L_f29; case 30: goto L_f30; case 31: goto L_f31; case 32: goto L_f32; case 33: goto L_f33; case 34: goto L_f34; case 35: goto L_f35; case 36: goto L_f36; case 37: goto L_f37; case 38: goto L_f38; case 39: goto L_f39; case 40: goto L_f40; case 41: goto L_f41; case 42: goto L_f42; case 43: goto L_f43; case 44: goto L_f44; case 45: goto L_f45; case 46: goto L_f46; case 47: goto L_f47; case 48: goto L_f48; case 49: goto L_f49;
        default: return 0;
        } }

  L_f1: ;
    /* ── 레지스터-레지스터: ALU (00–3B, op&7 ≤ 3) · TEST (84/85) · MOV (88–8B) ── */
    {   int cls = -1; UINT8 ai = 0;
        if (op < 0x40u && (op & 7u) <= 3u) { cls = 0; ai = (UINT8)((op >> 3) & 7u); }
        else if (op == 0x84u || op == 0x85u) cls = 1;
        else if (op >= 0x88u && op <= 0x8Bu) cls = 2;
        if (cls >= 0) {
            const UINT8 modrm = ib[p];
            const UINT8 rmi = (UINT8)(modrm & 7u), rgi = (UINT8)((modrm >> 3) & 7u);
            const UINT8 w = (op & 1u) ? wv : 1u;
            if ((modrm >> 6) != 3u) {                         /* 메모리 꼴 — 재료 = `op reg, [rsi]` 한 명령 · 구멍 = 재료 접근 헬퍼 (구멍 종류 0) */
                UINT8 mop, memf;
                if (cls == 0) {
                    if ((op & 7u) < 2u) { mop = (UINT8)(ai * 8u + ((w == 1u) ? 0u : 1u)); memf = (ai == 7u) ? JIT_MEMF_CMPTST : (UINT8)(JIT_MEMF_RMW | JIT_MEMF_LOAD); }
                    else                { mop = (UINT8)(ai * 8u + ((w == 1u) ? 2u : 3u)); memf = (ai == 7u) ? JIT_MEMF_CMPTST : JIT_MEMF_ALURM; }
                } else if (cls == 1) { mop = (UINT8)((w == 1u) ? 0x84u : 0x85u); memf = JIT_MEMF_CMPTST; }
                else { mop = op; memf = (op < 0x8Au) ? JIT_MEMF_STORE : JIT_MEMF_LOAD; }
                if (!jf_room(e, 0u)) return 0;
                dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
                if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf) || rmo.is_reg) return 0;
                if (memf & JIT_MEMF_RMW) {                            /* [m] op= r — proc 셸이 되면 셸 */
                    const int sh = jf_alu_shell(e, k, ai, w, &rmo, FALSE, regf, 0u, 0u, 0u);
                    if (sh >= 0) return sh ? (int)p2 : 0;
                }
                /* 재료 `op reg, [rsi]` (mop = op) — 정적 레코드 */
                if (!jf_xm(e, jf_mat_rm(mop, w, jf_hr(regf, w)), &rmo, k, memf, w, (UINT8)((cls != 2) ? JF_FL : 0u))) return 0;
                return (int)p2;
            }
            /* 목적·원천 — ALU 는 form 0/1 이 (rm ← reg) · 2/3 이 (reg ← rm) · TEST 는 (rm, reg) · MOV 는 88/89 (rm ← reg) · 8A/8B (reg ← rm) */
            UINT8 dst, src;
            if (cls == 0)      { if ((op & 7u) < 2u) { dst = rmi; src = rgi; } else { dst = rgi; src = rmi; } }
            else if (cls == 1) { dst = rmi; src = rgi; }
            else               { if (op < 0x8Au) { dst = rmi; src = rgi; } else { dst = rgi; src = rmi; } }
            if (!jf_room(e, JF_NOHOLE)) return 0;
            (void)jem_alu_rr_tab[cls][ai][(w == 1u) ? 0u : (w == 2u) ? 1u : 2u](e, dst, src);   /* emit/alu.jem — 넘침은 번역 루프가 본다 */
            return (int)(p + 1u);
        }
    }

    return 0;
  L_f49: ;
    /* ── MOVNTI [m32], r32 (0F C3 /r · 메모리 꼴만 · 앞가지 66/F2/F3 없음) — 게스트에게는 `mov [m32], r32` 다 (비시간 힌트는 캐시 일 ·
     *   단일 vCPU).  전에는 [jit-gap] → VM 잎이었고, CoW 폴트를 낸 저장이 JIT 쪽에서 사라져 보였다 (kvm.c §leaf-pf · 12-16). ── */
    {
        if (opsz || rep || repne) return 0;
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p + 1u;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, 4u, &rmo, &regf) || rmo.is_reg) return 0;
        if (!jf_room(e, 0u)) return 0;
        if (!jf_xm(e, jf_mat_rm(0x89u, 4u, jf_hr(regf, 4u)), &rmo, k, JIT_MEMF_STORE, 4u, 0u)) return 0;
        return (int)p2;
    }

    return 0;
  L_f2: ;
    /* ── 메모리-즉치: ALU [m],imm (80/81/83) · TEST [m],imm (F6/F7 /0) · MOV [m],imm (C6/C7 /0) — 재료 = `op [rsi], imm(w)` ──
     *   83 은 부호 확장한 imm(w) 를 81 로 (필드 폭 1 ≠ 구멍 폭 → 자리 없음).  [m] op= imm 은 proc 셸이 되면 셸 (`jf_alu_shell`). */
    {
        const UINT8 rg = (UINT8)((ib[p] >> 3) & 7u), w = (op & 1u) ? wv : 1u, iw = (op == 0x83u) ? 1u : w;
        const BOOLEAN mov = (op == 0xC6u || op == 0xC7u), tst = (op >= 0xF6u);
        if (mov && rg != 0u) return 0;
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf) || rmo.is_reg) return 0;
        if (p2 + iw > 15u) return 0;
        UINT32 raw = 0;
        for (UINT32 q = 0; q < iw; q++) raw |= (UINT32)ib[p2 + q] << (8u * q);
        const UINT32 sbit = 1u << (8u * iw - 1u);
        const UINT32 v = (iw < 4u && (raw & sbit)) ? (raw | ~((sbit << 1) - 1u)) : raw;
        if (!jf_room(e, 0u)) return 0;
        const BOOLEAN rmw = !mov && !tst && rg != 7u;
        if (rmw) {                                                /* [m] op= imm — proc 셸이 되면 셸 */
            const int sh = jf_alu_shell(e, k, rg, w, &rmo, TRUE, 0u, v, iw, p2);
            if (sh >= 0) return sh ? (int)(p2 + iw) : 0;
        }
        /* 재료 `op [rsi], imm(w)` — /n (TEST 는 /0) · 정적 틀 + 즉치 */
        const UINT8 o0 = (mov || tst) ? op : (UINT8)((w == 1u) ? 0x80u : 0x81u), rg0 = tst ? 0u : rg;
        const jf_msite_t site = { (UINT8)(g_jf_mat_mi[jf_mmi_ix(o0)][rg0][w == 2u].len - w), w, iw, p2, k };
        jlink_material_t mi_, mr_;
        if (!jf_xm(e, jf_mat_mi(&mi_, &mr_, o0, rg0, w, v, &site, e), &rmo, k, mov ? JIT_MEMF_STORE : rmw ? (UINT8)(JIT_MEMF_RMW | JIT_MEMF_LOAD) : JIT_MEMF_CMPTST,
                   w, (UINT8)(mov ? 0u : JF_FL))) return 0;
        return (int)(p2 + iw);
    }

    return 0;
  L_f3: ;
    /* ── MOV acc, moffs (A0/A1) · MOV moffs, acc (A2/A3) — EA = [seg:disp] (ModRM 없음) · 재료 = `mov al|eax, [rsi]` 꼴 ── */
    {
        const UINT8 w = (op & 1u) ? wv : 1u, dw = ad32 ? 4u : 2u;
        if (p + dw > 15u) return 0;
        UINT32 d = 0;
        for (UINT32 q = 0; q < dw; q++) d |= (UINT32)ib[p + q] << (8u * q);
        dmodrm_t rmo; __builtin_memset(&rmo, 0, sizeof rmo);
        rmo.base = rmo.index = 0xFFu;
        rmo.seg = (UINT8)((seg_ovr >= 0) ? seg_ovr : VM_SEG_DS);
        rmo.a32 = (UINT8)(ad32 ? 1u : 0u);
        rmo.disp = (INT32)d;
        if (!jf_room(e, 0u)) return 0;
        /* 재료 `mov al|eax, [rsi]` 꼴 (집 = RAX) — `op reg, [rsi]` 정적 레코드의 8A/8B · 88/89 */
        if (!jf_xm(e, jf_mat_rm((UINT8)(((op < 0xA2u) ? 0x8Au : 0x88u) + ((w == 1u) ? 0u : 1u)), w, 0u), &rmo, k,
                   (op < 0xA2u) ? JIT_MEMF_LOAD : JIT_MEMF_STORE, w, 0u)) return 0;
        return (int)(p + dw);
    }

    return 0;
  L_f4: ;
    /* ── 문자열 STOS · LODS · MOVS · SCAS · CMPS — proc 셸 (몸 = `call proc`) · REP 가 있으면 «런» proc.
     *   proc 은 폭 · 주소 폭 · (원천 세그먼트 — LODS · MOVS · CMPS) · (REPNE — CMPS · SCAS 런) 이 고른다.
     *   그 proc 이 안 구워지면 0. ── */
    {
        if (!jit_stub_on()) return 0;
        const UINT8 sw = (op & 1u) ? wv : 1u, seg = (UINT8)((seg_ovr >= 0) ? seg_ovr : VM_SEG_DS);
        const unsigned wi = (sw == 1u) ? 0u : (sw == 2u) ? 1u : 2u, a = ad32 ? 1u : 0u, rn = repne ? 1u : 0u;
        const BOOLEAN segk = (BOOLEAN)(op <= 0xA7u || op == 0xACu || op == 0xADu);   /* MOVS · CMPS · LODS — 원천 세그먼트가 열쇠 */
        if (segk && seg > 5u) return 0;
        unsigned ix;
        switch (op & 0xFEu) {
        case 0xAA: ix = rep ? DSL_OPPROC_STOS_RUN_P_BASE + DSL_PROC_STOS_RUN_P_IDX(wi, a, 0u, 0u) : DSL_OPPROC_STOS_P_BASE + DSL_PROC_STOS_P_IDX(wi, a, 0u, 0u); break;
        case 0xAC: ix = rep ? DSL_OPPROC_LODS_RUN_P_BASE + DSL_PROC_LODS_RUN_P_IDX(wi, a, 0u, 0u) * 6u + seg : DSL_OPPROC_LODS_P_BASE + DSL_PROC_LODS_P_IDX(wi, a, 0u, 0u) * 6u + seg; break;
        case 0xA4: ix = rep ? DSL_OPPROC_MOVS_RUN_P_BASE + DSL_PROC_MOVS_RUN_P_IDX(wi, a, 0u, 0u) * 6u + seg : DSL_OPPROC_MOVS_P_BASE + DSL_PROC_MOVS_P_IDX(wi, a, 0u, 0u) * 6u + seg; break;
        case 0xAE: ix = rep ? DSL_OPPROC_SCAS_RUN_P_BASE + DSL_PROC_SCAS_RUN_P_IDX(wi, a, 0u, rn, 0u) : DSL_OPPROC_SCAS_P_BASE + DSL_PROC_SCAS_P_IDX(wi, a, 0u, 0u); break;
        default:   ix = rep ? DSL_OPPROC_CMPS_RUN_P_BASE + DSL_PROC_CMPS_RUN_P_IDX(wi, a, 0u, rn, 0u) * 6u + seg : DSL_OPPROC_CMPS_P_BASE + DSL_PROC_CMPS_P_IDX(wi, a, 0u, 0u) * 6u + seg; break;
        }
        if (rep ? !jit_stkproc_get(ix, g_xlate_mode) : !jit_stkproc_get_t(ix, g_xlate_mode, 0, (BOOLEAN *)0)) return 0;
        if (!jf_room(e, JF_NOHOLE)) return 0;
        if (!jf_shell_call(e, k, ix)) return 0;
        return (int)p;
    }

    return 0;
  L_f5: ;
    /* ── CLD/STD (FC/FD) · CWD/CDQ (99) — 플래그를 파일로 내리고 몸을 낸 뒤 다시 올린다 (몸이 호스트 플래그를 깬다) ──
     *   CLD/STD = 파일 RFLAGS 의 DF 를 고치고 위 32 비트를 0 으로 · CWD = movsx esi, ax ; shr esi, 16 ; mov dx, si · CDQ = sar 31. */
    {
        const unsigned var = (op == 0xFCu) ? 0u : (op == 0xFDu) ? 1u : op32 ? 3u : 2u;
        if (!jf_room_n(e, JF_LONG)) return 0;
        jfe_flagx(e, var);
        return (int)p;
    }

    return 0;
  L_f6: ;
    /* ── LEAVE (C9) · RET imm16 (C2) — 스텁 판: SP 갱신은 고정 proc (SPSET · SPADD — SS.D 접기) ──
     *   LEAVE: [BP] 읽기 → ESI ; r8 = 그 값 ; esi = 집 EBP + w ; call SPSET ; 집 EBP = r8.
     *   RET imm16: 팝 → ESI ; rip 자리에 쓰고 ; esi = imm16 ; call SPADD — 블록을 끝낸다. */
    if (jit_stub_on()) {
        const UINT8 w = wv, hbp = g_jit_reg_home[5];
        if (!jf_room(e, (op == 0xC9u) ? 10u : 3u)) return 0;
        if (e->prc_n && *e->prc_n >= JIT_PRC_MAX) { g_xs.jf_short = TRUE; return 0; }
        if (!jit_stkproc_target((op == 0xC9u) ? JIT_OPPROC_SPSET : JIT_OPPROC_SPADD, jit_xlate_mode_now())) return 0;   /* 스택 구멍 뒤의 call 이 못 서는 판은 내기 전에 */
        const UINT32 l0 = e->len; const UINT8 imp0 = e->imp_n ? *e->imp_n : 0u, bad0 = g_imp_bad;
        if (op == 0xC9u) {
            if (!jf_bp_read(e, w, k)) return 0;
            (void)jem_leave_a_tab(e, hbp, w);                                                    /* r8 = 값 · esi = 집 EBP + w */
            if (!jf_shell_call(e, k, JIT_OPPROC_SPSET)) { e->len = l0; return 0; }
            (void)jem_leave_b_tab[(w == 2u) ? 1u : 0u](e, hbp);                                  /* 집 EBP = r8 */
            return (int)p;
        }
        if (p + 2u > 15u) return 0;
        const UINT32 imm = (UINT32)ib[p] | ((UINT32)ib[p + 1u] << 8);
        if (!jf_stk_hole(e, 3u, w, k, TRUE)) return 0;
        {   UINT32 at;                                                                           /* rip ← 팝 값 · esi = imm16 (즉치 자리) · r8 */
            (void)jem_ret_imm_tab[(w == 2u) ? 1u : 0u](e, imm, &at);
            jf_imm_site(e, k, at, 4u, 2u, p); }
        if (!jf_shell_call(e, k, JIT_OPPROC_SPADD)) { e->len = l0; if (e->imp_n) *e->imp_n = imp0; g_imp_bad = bad0; return 0; }
        if (e->fx) e->fx->ends_branch = 1u;
        return (int)(p + 2u);
    }

    return 0;
  L_f7: ;
    /* ── 세그먼트: MOV Sreg, r/m (8E) · MOV r/m, Sreg (8C) · PUSH Sreg (06/0E/16/1E · 0F A0/A8) · POP Sreg (07/17/1F · 0F A1/A9) ──
     *   모양은 모드 문맥이 고른다 : 리얼 = 선택자 · base = sel<<4 · V86 = proc seg_v86 ·
     *   PM = proc seg_pm (캐시) → 미스·SS 면 SEGLOAD 호출 스텁.  적재는 호스트 플래그를 깨므로 앞에서 내리고 뒤에서 올린다.
     *   POP Sreg 는 proc 셸만 (스텁 판) — 아니면 0.  그림자(SS) · §flat-axis 는 디코더의 판정. */
    {   int sg = -1, kind = -1;                                  /* kind: 0 MOV Sreg,r/m · 1 MOV r/m,Sreg · 2 PUSH · 3 POP */
        UINT32 pl = p;
        if (op == 0x8Eu || op == 0x8Cu) { sg = (ib[p] >> 3) & 7; kind = (op == 0x8Eu) ? 0 : 1; }
        else if (op == 0x06u || op == 0x0Eu || op == 0x16u || op == 0x1Eu) { sg = op >> 3; kind = 2; }
        else if (op == 0x07u || op == 0x17u || op == 0x1Fu) { sg = op >> 3; kind = 3; }
        else if (op == 0x0Fu && (ib[p] == 0xA0u || ib[p] == 0xA1u || ib[p] == 0xA8u || ib[p] == 0xA9u)) {
            sg = (ib[p] < 0xA8u) ? VM_SEG_FS : VM_SEG_GS; kind = (ib[p] & 1u) ? 3 : 2; pl = p + 1u; }
        if (kind >= 0) {
            if (kind == 0 && sg == VM_SEG_CS) {                  /* MOV CS, r/m — #UD */
                dmodrm_t rc_; UINT8 rf_; UINT32 pu = p;
                if (!decode_modrm(ib, &pu, ad32, seg_ovr, 2u, &rc_, &rf_)) return 0;
                if (!jf_room_n(e, JF_LONG)) { g_xs.jf_short = TRUE; return 0; }
                return jf_ud(e, flags_live, k, 2u, pu) ? (int)pu : 0;
            }
            if (sg > 5) return 0;
            const unsigned pe = (mode & 2u) ? 1u : 0u, v86 = (mode & 4u) ? 1u : 0u;
            if (kind == 0 || kind == 3) {                        /* 디코더의 판정 */
                if (sg == VM_SEG_SS && e->fx) e->fx->sets_shadow = 1u;
                if ((sg == VM_SEG_ES || sg == VM_SEG_SS || sg == VM_SEG_DS) && e->fx) e->fx->segw_data = (UINT8)(1u + (UINT8)sg);
            }
            if (kind == 3) {
                const unsigned px = DSL_OPPROC_POP_SREG_B_P_BASE + DSL_PROC_POP_SREG_B_P_IDX(wv == 4u ? 1u : 0u, pe) * 6u + (unsigned)sg;
                if (!jit_stub_on() || !jit_stkproc_get_t(px, g_xlate_mode, 0, (BOOLEAN *)0)) return 0;
                if (!jf_room(e, JF_NOHOLE) || !jf_shell_call(e, k, px)) return 0;
                return (int)pl;
            }
            if (kind == 2) {
                if (!jf_room(e, 4u)) return 0;
                const UINT32 l0 = e->len;
                (void)jem_sreg_rd_tab[2][0](e, (UINT32)sg, 0u);  /* esi = 선택자 (0 확장) */
                if (!jf_stk_hole(e, 4u, wv, k, FALSE)) { e->len = l0; return 0; }
                return (int)pl;
            }
            dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, 2u, &rmo, &regf)) return 0;
            if (!jf_room(e, rmo.is_reg ? JF_NOHOLE : 0u)) return 0;
            const UINT32 l0 = e->len; const UINT8 fl0 = *flags_live;
            if (kind == 1) {                                     /* MOV r/m, Sreg — 선택자 → 집 | [m] */
                (void)jem_sreg_rd_tab[rmo.is_reg ? 0u : 1u][op32 ? 0u : 1u](e, (UINT32)sg, g_jit_reg_home[rmo.rm_slot & 7u]);
                if (rmo.is_reg) return (int)p2;                  /* mov 집, esi|si — REG 구멍이라 REX 가 남는다 (0x40|B) */
                if (!jf_mat_hole_x(e, jf_sm_mov_m0r(2u, JR_R8), &rmo, k, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), 2u, 0u, (const jf_msite_t *)0, *flags_live)) { e->len = l0; return 0; }
                return (int)p2;
            }
            if (!rmo.is_reg) {                                   /* MOV Sreg, [m] — 내리고 레시피로 ESI */
                jit_flush_act(e, flags_live);
                if (!jf_mat_hole_x(e, JF_SMAT(&g_sm_movx16, jmat_movx_rm0(M, JR_RSI, 2, 4, FALSE)), &rmo, k, (UINT8)(JIT_MEMF_LOAD | JIT_MEMF_RES), 2u, JF_TO_RSI, (const jf_msite_t *)0, *flags_live)) {
                    e->len = l0; *flags_live = fl0; return 0; }
            }
            (void)jem_mov_sreg_tab[rmo.is_reg ? 0u : 1u][v86 ? 1u : pe ? 2u : 0u](e, flags_live,
                g_jit_reg_home[rmo.rm_slot & 7u], (UINT32)sg, k, (UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_HELPER_SEGLOAD_SEGLOAD, e->homes_live)));
            if (e->overflow) { e->len = l0; e->overflow = 0; *flags_live = fl0; return 0; }
            return (int)p2;
        }
    }

    return 0;
  L_f8: ;
    /* ── NOP (90) — 아무것도 안 낸다 (PAUSE = F3 90 은 접두 고리 뒤에서) ── */
    return (int)p;

    return 0;
  L_f9: ;
    /* ── LOOP (E2) · JCXZ/JECXZ (E3) rel8 — (E)CX 는 주소 폭 · taken 팔은 BRANCH_SITE (꼬리가 메운다) · 엣지 둘.
     *   목적지가 자기 자신인 LOOP(§loop-self) 는 블록을 안 끊는 한 명령 (아래).  게스트 플래그를 안 만진다 (jrcxz). ── */
    {
        if (p + 1u > 15u) return 0;
        const INT32 disp = (INT32)(INT8)ib[p]; p++;
        const UINT8 fw = (mode & 1u) ? 4u : 2u;
        if (op == 0xE2u && (UINT32)g_xlate_cum[k] + p + (UINT32)disp == (UINT32)g_xlate_cum[k]) {
            /* §loop-self — `loop $`.  플래그를 칸에 내리고 · (E)CX 를 겹(spin_loop_value)이 한 번에 줄인다 ·
             *   0 이 아니면 초인종(exit · PIC · TF · xcount)·예산을 보고 몸 머리로 되돈다 (블록을 안 끊는다) · 울리면 창 고리로 나간다. */
            const UINT8 cw = ad32 ? 4u : 2u;
            if (!jf_room_n(e, JF_LONG + 128u)) return 0;
            UINT8 fl = *flags_live;
            jb_flush_flags(e, &fl);
            const UINT32 body0 = e->len;
            UINT32 s0, s1;                                                        /* (E)CX −= 겹 · 0 이 아니면 s0 · 0 이면 s1 (끝) */
            (void)jem_spin_head_tab[(cw == 2u) ? 1u : 0u](e, (UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_HELPER_SPIN_LOOP_VALUE, e->homes_live)), &s0, &s1);
            je_patch_fwd(e, s0);
            const UINT32 s2 = je_doorbell_ask(e, JSYM_ADDR(JIT_EXIT, g_jit_exit));
            const UINT32 s3 = je_doorbell_ask(e, JSYM_ADDR(PIC_DIRTY, __pic_irq_dirty));
            const UINT32 after3 = e->len;                                          /* §again-if0 — IF=0 이면 여기 (TF 검사) 로 되돈다 */
            UINT32 s4, xz;
            (void)jem_tf_test_tab(e, &s4);                                         /* TF 면 나간다 */
            const UINT32 s5 = je_doorbell_ask(e, JSYM_ADDR(XCOUNT_ARM, g_xcount_arm32));
            (void)jem_jmp_to_tab(e, body0);                                        /* again */
            je_patch_fwd(e, s5);
            (void)jem_spin_budget_tab(e, &xz);                                     /* 예산 하나 센다 (0 이면 xz) */
            (void)jem_jmp_to_tab(e, body0);                                        /* again (센 뒤) */
            je_patch_fwd8(e, xz);
            (void)jem_ecx_esi_tab(e);
            {   /* ★§again-if0 — DSL `again` 과 같은 규칙: dirty 가 섰어도 게스트 IF=0 이면 이 경계는 적격이 아니다 (서비스가 안 소비하고
                 *   남긴다 — run.c §irq-doorbell) → 나가지 않고 TF 검사로 되돈다.  LOOP 는 IF 를 못 바꾼다.  ESI = TF 검사와 같은 스크래치. */
                const UINT32 xr = je_jmp_fwd(e);                                   /* 예산 0 출구는 아래 IF 블록을 건너뛴다 */
                je_patch_fwd(e, s3);
                je_load  (e, JR_RSI, 4, JIT_RFLAGS_DISP);
                je_alu_ri(e, JALU_AND, 4, JR_RSI, 0x200u);
                je_u8(e, 0x0F); je_u8(e, 0x84); je_u32(e, (UINT32)(after3 - (e->len + 4u)));   /* jz — IF=0: 되돈다 */
                je_patch_fwd(e, xr); }
            je_patch_fwd(e, s2); je_patch_fwd(e, s4);
            /* ★§loop-self-shadow (2026-12-04) — 이 출구는 한 바퀴 (CX −1) 를 끝낸 뒤라 이 LOOP 가 그림자 명령이었으면 그림자는 끝났다.
             *   그런데 done = k (rip 이 다시 이 LOOP) 라 블록 끝 감소도 정산 (§shadow-settle · 폴스루에만) 도 못 받는다 → `sti ; loop $`
             *   에서 그림자 1 이 남아 서비스가 IRQ 를 부적격으로 보고, dirty 가 남아 다음 바퀴에 또 나가기를 0x7000 번 — IRQ0 이 루프
             *   내내 못 들어갔다 (실 Award POST 타이머 시험 E000:0F94 · HYBRID 실측 IF=1 shadow=1 · DESIGN-HYBRID §5.22). */
            if (g_xlate_shadow_open) je_store_imm_d(e, 1u, JR_BASE, JIT_SHADOW_OFF, 0u);
            je_irq_window_ring(e, JSYM_ADDR(JIT_EXIT, g_jit_exit), JSYM_ADDR(SIDE_EXIT, g_jit_side_exit));
            je_epilogue(e, 0u);
            {   const UINT32 kat = e->k_at;
                const UINT32 kv = k | ((g_je_exit_cyc ? g_je_exit_cyc(k, FALSE) : 0u) << JIT_RET_CYC_SHIFT);
                if (kat + 4u <= e->len) __builtin_memcpy(e->buf + kat, &kv, 4);
                e->k_at = 0xFFFFFFFFu; }
            je_patch_fwd(e, s1);
            if (!fl) { jb_flags_load(e); fl = 1u; }
            *flags_live = fl;
            if (e->overflow) return 0;
            return (int)p;
        }
        if (!jf_room_n(e, JF_LONG)) return 0;
        jfe_loop(e, op == 0xE2u, ad32 != 0);
        jit_edge_note(k, (UINT8)p, disp, wv, fw, TRUE);
        if (e->fx) e->fx->ends_branch = 1u;
        return (int)p;
    }

    return 0;
  L_f10: ;
    /* ── PUSHA/POPA (60/61) — 스텁 판: SP 되돌림 기록 (레시피 6) ; call 스택 proc (폭이 고른다) ── */
    if (jit_stub_on()) {
        const unsigned ix = (op == 0x60u) ? DSL_OPPROC_PUSHA_P_BASE + DSL_PROC_PUSHA_P_IDX(wv == 4u ? 1u : 0u, 0u)
                                          : DSL_OPPROC_POPA_P_BASE + DSL_PROC_POPA_P_IDX(wv == 4u ? 1u : 0u, 0u);
        if (!jit_stkproc_get(ix, g_xlate_mode) || !jf_room(e, 6u)) return 0;
        if (e->prc_n && *e->prc_n >= JIT_PRC_MAX) { g_xs.jf_short = TRUE; return 0; }
        if (!jit_stkproc_target(ix, jit_xlate_mode_now())) return 0;
        const UINT32 h0 = e->len;
        if (!jf_sp_undo(e, k)) return 0;
        if (!jf_shell_call(e, k, ix)) { e->len = h0; g_xs.spundo = FALSE; return 0; }
        return (int)p;
    }

    return 0;
  L_f11: ;
    /* ── INT n (CD) · INT3 (CC) · INTO (CE) — proc 셸: 인자 = vec | ilen<<8 | 종류<<16 · 다음 rip → call flow_int → 새 rip.
     *   스텁 판 · VM 위임 마스크(FB_INTN) 밖일 때 · 블록 끝 (종결자 셸이라 proc 의 쓰기도 DEFER). ── */
    if (!(g_fb_mask & FB_INTN) && jit_stub_on()) {
        UINT32 pe2 = p, imm;
        if (op == 0xCDu) { if (p + 1u > 15u) return 0; imm = (UINT32)ib[p] | ((p + 1u) << 8); pe2 = p + 1u; }
        else imm = ((op == 0xCCu) ? 3u : 4u) | (p << 8) | (((op == 0xCCu) ? 1u : 2u) << 16);
        const unsigned ix = DSL_OPPROC_FLOW_INT_P_BASE + DSL_PROC_FLOW_INT_P_IDX(wv == 4u ? 1u : 0u, 0u, 0u, 0u);
        const UINT32 v[2] = { imm, g_xlate_rip + (UINT32)g_xlate_cum[k] + pe2 };
        static const UINT8 pa[2] = { 0u, 2u }, zx[2] = { 0u, 0u };
        if (!jf_flow_shell(e, k, ix, v, pa, zx, 2u, FALSE)) return 0;
        return (int)pe2;
    }

    return 0;
  L_f12: ;
    /* ── LES/LDS (C4/C5) · LSS/LFS/LGS (0F B2/B4/B5) — proc 셸 (스텁 판): `lea esi, EA ; call` → 오프셋 = ESI 결과
     *   → 목적 집 (REG 구멍 — REX 0x40|B 가 남는다).  proc 은 폭 · PE · 먼 포인터의 세그먼트가 고른다. ── */
    {
        const UINT8 o2 = (op == 0x0Fu) ? ib[p] : 0u;
        if (e->fx) {                                          /* §flat-axis — 디코더의 판정 */
            if (op == 0xC5u) e->fx->segw_data = (UINT8)(1u + VM_SEG_DS);
            else if (op == 0xC4u) e->fx->segw_data = (UINT8)(1u + VM_SEG_ES);
            else if (o2 == 0xB2u) e->fx->segw_data = (UINT8)(1u + VM_SEG_SS);
        }
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p + (o2 ? 1u : 0u);
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, wv, &rmo, &regf) || rmo.is_reg || rmo.seg > 5u || !jit_stub_on()) return 0;
        const unsigned pe = (mode & 2u) ? 1u : 0u, wi = (wv == 4u) ? 1u : 0u;
        const unsigned ix = (op == 0xC4u) ? DSL_OPPROC_LES_P_BASE + DSL_PROC_LES_P_IDX(wi, 0u, pe) * 6u + rmo.seg
                          : (op == 0xC5u) ? DSL_OPPROC_LDS_P_BASE + DSL_PROC_LDS_P_IDX(wi, 0u, pe) * 6u + rmo.seg
                          : (o2 == 0xB2u) ? DSL_OPPROC_LSS_P_BASE + DSL_PROC_LSS_P_IDX(wi, 0u, pe) * 6u + rmo.seg
                          : (o2 == 0xB4u) ? DSL_OPPROC_LFS_P_BASE + DSL_PROC_LFS_P_IDX(wi, 0u, pe) * 6u + rmo.seg
                          :                 DSL_OPPROC_LGS_P_BASE + DSL_PROC_LGS_P_IDX(wi, 0u, pe) * 6u + rmo.seg;
        if (!jf_room(e, 5u)) return 0;
        if (jf_ea_shell(e, k, ix, &rmo, FALSE, 0u, 0u, 0u) != 1) return 0;
        (void)jem_r8_rdi_tab(e);                                                           /* r8 = rsi ; rdi = r8 */
        (void)jem_to_home_tab[1][(wv == 2u) ? 1u : 0u](e, g_jit_reg_home[regf & 7u]);      /* mov 집, edi|di */
        return (int)p2;
    }

    return 0;
  L_f13: ;
    /* ── IN/OUT — 즉치 포트 (E4–E7) · DX 포트 (EC–EF): 플래그를 내리고 · esi = 포트 · r11d = 폭 | in<<8 | imm<<9 ·
     *   r10d = 다음 rip · edi = k → INOUT 호출 스텁 (CS.D 가 고른다) · 다시 올림.  누산기는 장치 ABI 의 것 (자리 없음).
     *   꼬리는 디코더의 판정: IN · 리맵 창 밖 블록의 OUT 은 창을 열고 잇는다 — 리맵 창(A0000–FFFFF) 안의 OUT 은 끊는다. ── */
    {
        const BOOLEAN in = (op == 0xE4u || op == 0xE5u || op == 0xECu || op == 0xEDu), ip = (op <= 0xE7u);
        const UINT8 sz = (op & 1u) ? wv : 1u, rw = (mode & 1u) ? 4u : 2u;
        UINT32 port = 0u;
        if (ip) { if (p + 1u > 15u) return 0; port = ib[p]; p++; }
        if (!jf_room_n(e, JF_LONG)) return 0;
        jfe_io(e, ip, in, sz, rw == 4u, port, g_xlate_rip + (UINT32)g_xlate_cum[k] + p, k);
        if (ip) jf_imm_bad(e);
        if (e->fx) {
            if (in || !(blk_pg >= 0xA0000u && blk_pg < 0x100000u)) e->fx->opens_window = 1u;
            else { e->fx->ends_soft = 1u; e->fx->no_chain = 1u; }
        }
        return (int)p;
    }

    return 0;
  L_f14: ;
    /* ── POP [m] (8F /0) — SP 되돌림 기록 · 팝 → ESI · r8 = 값 · 재료 `mov [rsi], r8` (쓰기 — SP 를 먼저 옮긴 뒤의 EA) ── */
    if ((ib[p] >> 6) == 3u && ((ib[p] >> 3) & 7u) == 0u) {   /* POP r (8F /0 레지스터) — POP r (58+r) 과 같은 바이트 */
        const UINT8 hr = g_jit_reg_home[ib[p] & 7u];
        if (!jf_room(e, 3u)) return 0;
        if (!jf_stk_hole(e, 3u, wv, k, FALSE)) return 0;
        (void)jem_to_home_tab[0][op32 ? 0u : 1u](e, hr);                                   /* mov 집, esi|si */
        return (int)(p + 1u);
    }
    if ((ib[p] >> 6) != 3u && ((ib[p] >> 3) & 7u) == 0u) {
        const UINT8 w = wv;
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf) || rmo.is_reg) return 0;
        if (e->len + JF_BODY + g_insn_bound_hole[6] + g_insn_bound_hole[3] + g_insn_bound_hole[0] + JIT_INSN_GLUE > e->cap) { g_xs.jf_short = TRUE; return 0; }   /* 구멍 셋 */
        const UINT32 l0 = e->len; const BOOLEAN su0 = g_xs.spundo;
        const UINT16 sts0 = e->sts_n ? *e->sts_n : 0u, prc0 = e->prc_n ? *e->prc_n : 0u;
        if (!jf_sp_undo(e, k)) return 0;
        if (!jf_stk_hole(e, 3u, w, k, FALSE)) { e->len = l0; g_xs.spundo = su0; return 0; }
        (void)jem_r8_rsi_tab(e);
        if (!jf_mat_hole_x(e, jf_sm_mov_m0r(w, JR_R8), &rmo, k, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), w, 0u, (const jf_msite_t *)0, *flags_live)) {
            e->len = l0; g_xs.spundo = su0; if (e->sts_n) *e->sts_n = sts0; if (e->prc_n) *e->prc_n = prc0; return 0; }
        return (int)p2;
    }

    return 0;
  L_f15: ;
    /* ── IRET (CF) — proc 셸 (인자 = ilen · 다음 rip) · 뒤에 IRQ 창 (IF 가 오를 수 있다).
     *   리얼 · V86 의 16 비트 꼴은 C 겹 없는 `iret_rm_p` (RETF 리얼과 같은 셸) — 사건 비용은 명령 레코드에. ── */
    if (!(g_fb_mask & FB_IRET) && wv == 2u && (!(mode & 2u) || (mode & 4u))) {
        const unsigned ix = DSL_OPPROC_IRET_RM_P_BASE + DSL_PROC_IRET_RM_P_IDX(0u, (mode & 2u) ? 1u : 0u);
        UINT32 v[1]; UINT8 pa[1], zx[1] = { 0u };
        if (!jf_flow_shell(e, k, ix, v, pa, zx, 0u, TRUE)) return 0;
        if (e->fx) e->fx->opens_window = 1u;
        jit_plan_add_cyc(k, cpu_timing_event((mode & 4u) ? CPU_EV_IRET_V86 : CPU_EV_IRET_RM));
        return (int)p;
    }
    if (!(g_fb_mask & FB_IRET)) {
        const unsigned ix = DSL_OPPROC_FLOW_IRET_P_BASE + DSL_PROC_FLOW_IRET_P_IDX(wv == 4u ? 1u : 0u, 0u, 0u, 0u);
        const UINT32 v[2] = { p, g_xlate_rip + (UINT32)g_xlate_cum[k] + p };
        static const UINT8 pa[2] = { 0u, 2u }, zx[2] = { 0u, 0u };
        if (!jf_flow_shell(e, k, ix, v, pa, zx, 2u, FALSE)) return 0;
        if (e->fx) e->fx->opens_window = 1u;
        return (int)p;
    }

    return 0;
  L_f16: ;
    /* ── far RETF (CB) · RETF imm16 (CA) · CALL ptr16:16 (9A) · JMP ptr16:16 (EA) — proc 셸 (VM 위임 마스크 FB_FAR 밖).
     *   리얼·V86 + 16 비트: retf_rm · retfi_rm · callf_rm · jmpf_rm (즉치 = 인코딩 그대로 off | sel<<16).
     *   PM(¬V86): retf_pm (adj | ilen<<16 | imm<<24) · callf_pm/jmpf_pm (off · sel | ilen<<16).  그 밖은 0. ── */
    if (!(g_fb_mask & FB_FAR)) {
        const BOOLEAN rm = (!(mode & 2u) || (mode & 4u)), retf = (op == 0xCBu || op == 0xCAu);
        const unsigned pe = (mode & 2u) ? 1u : 0u;
        UINT32 p2 = p, adj = 0u, off = 0u, sel = 0u;
        if (op == 0xCAu) { if (p2 + 2u > 15u) return 0; adj = (UINT32)ib[p2] | ((UINT32)ib[p2 + 1u] << 8); p2 += 2u; }
        if (!retf) {
            const UINT32 ow = (rm && wv == 2u) ? 2u : wv;
            if (p2 + ow + 2u > 15u) return 0;
            for (UINT32 q = 0; q < ow; q++) off |= (UINT32)ib[p2 + q] << (8u * q);
            p2 += ow; sel = (UINT32)ib[p2] | ((UINT32)ib[p2 + 1u] << 8); p2 += 2u;
        }
        const UINT32 next = g_xlate_rip + (UINT32)g_xlate_cum[k] + p2;
        UINT32 v[3]; UINT8 pa[3], zx[3] = { 0u, 0u, 0u }; unsigned n = 0, ix;
        if (rm && wv != 2u) {                                       /* 32 비트 오퍼랜드 — 겹 꼴 */
            if (!jf_room_n(e, 256u)) return 0;
            const UINT32 i0 = retf ? (adj | (p2 << 16) | ((op == 0xCAu) ? (1u << 24) : 0u)) : off;
            return jf_far_flow(e, flags_live, k, op, wv, p2, i0, retf ? 0u : (sel | (p2 << 16)), (const dmodrm_t *)0, op == 0x9Au) ? (int)p2 : 0;
        }
        if (rm) {
            if (op == 0xCBu)      { ix = DSL_OPPROC_RETF_RM_P_BASE + DSL_PROC_RETF_RM_P_IDX(0u, pe); }
            else if (op == 0xCAu) { ix = DSL_OPPROC_RETFI_RM_P_BASE + DSL_PROC_RETFI_RM_P_IDX(0u, 0u, pe); v[0] = adj; pa[0] = 0u; zx[0] = 1u; n = 1u; }
            else if (op == 0x9Au) { ix = DSL_OPPROC_CALLF_RM_P_BASE + DSL_PROC_CALLF_RM_P_IDX(0u, 0u, pe);
                                    v[0] = off | (sel << 16); pa[0] = 0u; v[1] = next; pa[1] = 2u; n = 2u; }
            else                  { ix = DSL_OPPROC_JMPF_RM_P_BASE + DSL_PROC_JMPF_RM_P_IDX(0u, 0u, pe); v[0] = off | (sel << 16); pa[0] = 0u; n = 1u; }
        } else {
            const unsigned wi = (wv == 4u) ? 1u : 0u;
            if (retf) { ix = DSL_OPPROC_RETF_PM_P_BASE + DSL_PROC_RETF_PM_P_IDX(wi, 0u, 1u);
                        v[0] = adj | (p2 << 16) | ((op == 0xCAu) ? (1u << 24) : 0u); pa[0] = 0u; v[1] = next; pa[1] = 2u; n = 2u; }
            else { ix = (op == 0x9Au) ? DSL_OPPROC_CALLF_PM_P_BASE + DSL_PROC_CALLF_PM_P_IDX(wi, 0u, 1u) : DSL_OPPROC_JMPF_PM_P_BASE + DSL_PROC_JMPF_PM_P_IDX(wi, 0u, 1u);
                   v[0] = off; pa[0] = 0u; v[1] = sel | (p2 << 16); pa[1] = 1u; v[2] = next; pa[2] = 2u; n = 3u; }
        }
        if (!jf_flow_shell(e, k, ix, v, pa, zx, n, rm)) return 0;
        if (rm) jit_plan_add_cyc(k, cpu_timing_event(retf ? CPU_EV_RETF_RM : (op == 0x9Au) ? CPU_EV_CALLF_RM : CPU_EV_JMPF_RM));   /* §pacer — C 입구 (ih_retf · ih_callf · ih_jmpf) 와 같은 사건 비용 */
        return (int)p2;
    }

    return 0;
  L_f17: ;
    /* ── ENTER iw, ib (C8) — 플래그를 내리고 · esi = alloc · r11 = level & 31 · r10 = 폭 · edi = k → ENTER 호출 스텁 · 올림.
     *   즉치 둘을 한 값(alloc | level<<16)으로 접어 싣는다 — 자리를 못 믿는다. ── */
    {
        if (p + 3u > 15u) return 0;
        const UINT32 imm = ((UINT32)ib[p] | ((UINT32)ib[p + 1u] << 8)) | (((UINT32)ib[p + 2u] & 0x1Fu) << 16);
        p += 3u;
        if (!jf_room_n(e, JF_LONG)) return 0;
        jfe_enter(e, wv == 4u, imm, k);
        jf_imm_bad(e);
        return (int)p;
    }

    return 0;
  L_f18: ;
    /* ── 레지스터-즉치 ── */
    {   int cls = -1; UINT8 ai = 0, dst = 0, w = 0, iw = 0;   /* cls: 0 ALU · 1 TEST · 2 MOV */
        UINT32 at = 0;                                        /* 즉치의 게스트 오프셋 */
        if ((op == 0x80u || op == 0x81u || op == 0x83u || op == 0xC6u || op == 0xC7u)) {
            const UINT8 modrm = ib[p];
            if ((modrm >> 6) != 3u) return 0;
            const UINT8 rg = (UINT8)((modrm >> 3) & 7u);
            if (op >= 0xC6u) { if (rg != 0u) return 0; cls = 2; } else { cls = 0; ai = rg; }
            dst = (UINT8)(modrm & 7u);
            w = (op == 0x80u || op == 0xC6u) ? 1u : wv;
            iw = (op == 0x81u || op == 0xC7u) ? w : 1u;
            at = p + 1u;
        } else if (op < 0x40u && ((op & 7u) == 4u || (op & 7u) == 5u)) {
            cls = 0; ai = (UINT8)((op >> 3) & 7u); dst = 0u; w = (op & 1u) ? wv : 1u; iw = w; at = p;
        } else if ((op == 0xF6u || op == 0xF7u) && (ib[p] >> 6) == 3u && ((ib[p] >> 3) & 7u) <= 1u) {   /* /1 = TEST 별칭 */
            cls = 1; dst = (UINT8)(ib[p] & 7u); w = (op & 1u) ? wv : 1u; iw = w; at = p + 1u;
        } else if (op == 0xA8u || op == 0xA9u) {
            cls = 1; dst = 0u; w = (op & 1u) ? wv : 1u; iw = w; at = p;
        } else if (op >= 0xB0u && op <= 0xBFu) {
            cls = 2; dst = (UINT8)(op & 7u); w = (op < 0xB8u) ? 1u : wv; iw = w; at = p;
        }
        if (cls >= 0) {
            if (at + iw > 15u) return 0;
            UINT32 raw = 0;
            for (UINT32 q = 0; q < iw; q++) raw |= (UINT32)ib[at + q] << (8u * q);
            const UINT32 sbit = 1u << (8u * iw - 1u);
            const UINT32 v = (iw < 4u && (raw & sbit)) ? (raw | ~((sbit << 1) - 1u)) : raw;   /* read_imm 과 같은 부호 확장 */
            if (!jf_room(e, JF_NOHOLE)) return 0;
            (void)jem_alu_ri_tab[cls][ai][(w == 1u) ? 0u : (w == 2u) ? 1u : 2u](e, dst, v);   /* emit/alu.jem — 즉치는 마지막 w 바이트 */
            jf_imm_site(e, k, e->len - w, w, iw, at);
            return (int)(at + iw);
        }
    }
    return 0;
  L_f19: ;
    /* ── PUSH imm (68/6A) — `mov esi, imm32` (부호 확장) ; 스택 구멍 (레시피 4 · 값 = ESI) ── */
    {
        const UINT8 iw = (op == 0x6Au) ? 1u : wv;
        if (p + iw > 15u) return 0;
        UINT32 raw = 0;
        for (UINT32 q = 0; q < iw; q++) raw |= (UINT32)ib[p + q] << (8u * q);
        const UINT32 sbit = 1u << (8u * iw - 1u);
        const UINT32 v = (iw < 4u && (raw & sbit)) ? (raw | ~((sbit << 1) - 1u)) : raw;
        if (!jf_room(e, 4u)) return 0;
        const UINT32 l0 = e->len; const UINT8 imp0 = e->imp_n ? *e->imp_n : 0u, bad0 = g_imp_bad;
        (void)jem_push_imm_tab(e, v);                      /* emit/reg.jem — `mov esi, imm32` */
        jf_imm_site(e, k, e->len - 4u, 4u, iw, p);
        if (!jf_stk_hole(e, 4u, wv, k, FALSE)) { e->len = l0; if (e->imp_n) *e->imp_n = imp0; g_imp_bad = bad0; return 0; }
        return (int)(p + iw);
    }

    return 0;
  L_f20: ;
    /* ── FF /6 PUSH r/m · /4 JMP r/m · /2 CALL r/m — 게스트 플래그를 안 만지므로 산 채로 둔다 (구멍은 MOV · PUSH reg 처럼 산 플래그로 부른다).
     *   값은 ESI 로: 레지스터는 `movzx esi, 집16` | `mov esi, 집` · 메모리는 재료 `movzx esi, word [rsi]` | `mov esi, [rsi]`.
     *   JMP/CALL 은 rip 자리에 쓰고 블록을 끝낸다 · CALL 은 목적지를 [rbp-0x80] 에 맡기고 다음 rip 을 푸시한다 (종결자 저장). ── */
    {
        const UINT8 rg = (UINT8)((ib[p] >> 3) & 7u), w = wv;
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf)) return 0;
        if (!jf_room2(e, rmo.is_reg ? JF_NOHOLE : 0u, (rg == 4u) ? JF_NOHOLE : 4u)) return 0;
        const UINT32 l0 = e->len; const UINT8 fl0 = *flags_live;
        if (rmo.is_reg)
            (void)jem_home_esi_tab[(w == 4u) ? 2u : 1u](e, g_jit_reg_home[rmo.rm_slot & 7u]);
        else {
            const jlink_material_t *const md = JF_SMAT(&g_sm_esi16[w == 4u],      /* `movzx esi, word [rsi]` | `mov esi, [rsi]` */
                (w == 4u) ? jmat_add(M, 0u, 0u, 0x8Bu, 0u, 6u, 0u, 0u, 0u, 0u) : jmat_add(M, 0u, 0u, 0x0Fu, 0xB7u, 6u, 0u, 0u, 0u, 0u));
            if (!jf_mat_hole(e, md, &rmo, k, JIT_MEMF_LOAD, w, JF_TO_RSI, (const jf_msite_t *)0)) {
                e->len = l0; *flags_live = fl0; return 0; }
        }
        if (rg == 6u) {
            if (!jf_stk_hole(e, 4u, w, k, FALSE)) { e->len = l0; *flags_live = fl0; return 0; }
            return (int)p2;
        }
        if (rg == 2u) {
            (void)jem_callrm_a_tab(e, g_xlate_rip + (UINT32)g_xlate_cum[k] + p2);        /* [rbp-0x80] = 목적지 · esi = 다음 rip */
            if (!jf_stk_hole(e, 4u, w, k, TRUE)) { e->len = l0; *flags_live = fl0; return 0; }
            g_xs.term_store = TRUE;
            (void)jem_callrm_b_tab[(w == 2u) ? 1u : 0u](e);                               /* esi = 목적지 */
        }
        (void)jem_rip_esi_tab(e);                                                         /* rip ← esi */
        if (e->fx) e->fx->ends_branch = 1u;
        return (int)p2;
    }

    return 0;
  L_f21: ;
    /* ── 단항 레지스터: INC/DEC (40–4F · FE/FF /0 /1) · NOT/NEG (F6/F7 /2 /3) ── */
    {   int un = -1; UINT8 dst = 0, w = 0; UINT32 len = 0;
        if (op >= 0x40u && op <= 0x4Fu) { un = (op < 0x48u) ? 0 : 1; dst = (UINT8)(op & 7u); w = wv; len = p; }
        else if (op == 0xFEu || op == 0xFFu || op == 0xF6u || op == 0xF7u) {
            const UINT8 modrm = ib[p], rg = (UINT8)((modrm >> 3) & 7u);
            if (op == 0xFEu && rg > 1u) return 0;             /* FE /2–/7 — 없다 (FF 는 /0 /1 · F6/F7 은 /2 /3 만 온다 — §jf-route) */
            un = rg;
            if ((modrm >> 6) != 3u) {                         /* [m] — proc 셸이 되면 셸 · 아니면 인라인 RMW 재료 `op /n [rsi]` */
                const UINT8 wm = (op & 1u) ? wv : 1u;
                dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
                if (!decode_modrm(ib, &p2, ad32, seg_ovr, wm, &rmo, &regf) || rmo.is_reg) return 0;
                if (!jf_room(e, 0u)) return 0;
                const int sh = jf_unary_shell(e, k, (unsigned)un, wm, &rmo);
                if (sh >= 0) return sh ? (int)p2 : 0;
                const jlink_material_t *const mb = JF_SMAT(&g_sm_unary[un][jf_wi3(wm)],   /* `op /un [rsi]` */
                    jmat_add(M, wm == 2u, 0u, (UINT8)((un <= 1) ? ((wm == 1u) ? 0xFEu : 0xFFu) : ((wm == 1u) ? 0xF6u : 0xF7u)), 0u, (UINT8)un, 0u, 0u, 0u, 0u));
                if (!jf_mat_hole(e, mb, &rmo, k, (UINT8)(JIT_MEMF_RMW | JIT_MEMF_LOAD), wm, (UINT8)((un == 2) ? 0u : JF_FL),
                                 (const jf_msite_t *)0)) return 0;
                return (int)p2;
            }
            dst = (UINT8)(modrm & 7u); w = (op & 1u) ? wv : 1u; len = p + 1u;
        }
        if (un >= 0) {
            if (!jf_room(e, JF_NOHOLE)) return 0;
            (void)jem_un_r_tab[un][(w == 1u) ? 0u : (w == 2u) ? 1u : 2u](e, dst);   /* emit/reg.jem */
            return (int)len;
        }
    }

    return 0;
  L_f22: ;
    /* ── PUSH r (50–57) · POP r (58–5F) ── */
    {
        const UINT8 r = (UINT8)(op & 7u);
        const UINT32 l0 = e->len;
        if (op < 0x58u) {
            if (!jf_room(e, 4u)) return 0;
            (void)jem_push_src_tab[op32 ? 1u : 0u](e, r);                                   /* emit/reg.jem — 값 → ESI */
            if (!jf_stk_hole(e, 4u, wv, k, FALSE)) { e->len = l0; return 0; }
        } else {
            if (!jf_room(e, 3u)) return 0;
            if (!jf_stk_hole(e, 3u, wv, k, FALSE)) return 0;
            (void)jem_pop_dst_tab[op32 ? 1u : 0u](e, r);                                    /* emit/reg.jem — ESI|SI → 집 */
        }
        return (int)p;
    }

    return 0;
  L_f23: ;
    /* ── 가까운 분기: Jcc rel8/rel (70–7F · 0F 80–8F) · JMP rel (EB/E9) · CALL rel (E8) · RET (C3) ──
     *   블록 안 되돌기 목적지면 호스트 분기 하나 (`jit_inblock_act` 와 같은 판정·바이트).  rip 셋은 절대값. */
    {   int br = -1; UINT8 cc = 0; UINT32 immn = 0;   /* br: 0 jcc · 1 jmp · 2 call · 3 ret */
        if (op >= 0x70u && op <= 0x7Fu) { br = 0; cc = (UINT8)(op & 0xFu); immn = 1u; }
        else if (op == 0x0Fu && ib[p] >= 0x80u && ib[p] <= 0x8Fu) { br = 0; cc = (UINT8)(ib[p] & 0xFu); immn = wv; p++; }
        else if (op == 0xEBu || op == 0xE9u) { br = 1; immn = (op == 0xEBu) ? 1u : wv; }
        else if (op == 0xE8u) { br = 2; immn = wv; }
        else if (op == 0xC3u) { br = 3; }
        if (br >= 0) {
            INT32 disp = 0;
            if (immn) {
                if (p + immn > 15u) return 0;
                UINT32 raw = 0;
                for (UINT32 q = 0; q < immn; q++) raw |= (UINT32)ib[p + q] << (8u * q);
                const UINT32 sbit = 1u << (8u * immn - 1u);
                disp = (INT32)((immn < 4u && (raw & sbit)) ? (raw | ~((sbit << 1) - 1u)) : raw);
                p += immn;
            }
            const UINT8 ilen = (UINT8)p, fw = (mode & 1u) ? 4u : 2u, w = wv;
            const UINT32 cur = g_xlate_rip + (UINT32)g_xlate_cum[k], next = cur + (UINT32)ilen, target = next + (UINT32)disp;
            if (br <= 1) {                                       /* 블록 안 되돌기 판정 */
                UINT32 tk_rip = g_xlate_rip + (UINT32)g_xlate_cum[k] + (UINT32)ilen + (UINT32)disp; if (w == 2u) tk_rip &= 0xFFFFu;
                const int kt = (g_xlate_inblock_blk && !g_xlate_shadow_open) ? jit_inblock_target(k, tk_rip) : -1;
                if (kt >= 0 && (g_xlate_fpu[kt] == 0u || g_xlate_fpu[kt] == *e->fpu_live) && jit_inblock_room(e)) {
                    /* 블록 안 되돌기 (DESIGN-CHAIN §7-f) — 호스트 분기 하나 · Jcc 는 조건이 호스트 플래그에서 · JMP 는 블록을 무르게 끝낸다 */
                    if (br == 0 && !*flags_live) jb_flags_load(e);
                    jit_emit_inblock_jump(e, (br == 0) ? cc : 0xFFu, k, (UINT32)kt, tk_rip, flags_live);
                    if (br == 1 && e->fx) e->fx->ends_soft = 1u;
                    return (int)p;
                }
            }
            if (!jf_room(e, (br == 2) ? 4u : (br == 3) ? 3u : JF_NOHOLE)) return 0;
            const UINT32 l0 = e->len;
            if (br == 0) {                                       /* jcc rel32 — taken = BRANCH_SITE (꼬리가 메운다) */
                (void)jem_jcc_fwd_tab[cc](e, &g_xs.edge_brsite);
                jit_edge_note(k, ilen, disp, w, fw, TRUE);
            } else if (br == 1) {                                /* rip 셋 (플래그는 산 채로) */
                if (!jf_room_n(e, JF_LONG)) return 0;
                jfe_jmp(e, w == 4u, target);
                jit_edge_note(k, ilen, disp, w, (UINT8)((mode & 1u) ? 4u : 2u), FALSE);
            } else if (br == 2) {
                (void)jem_esi_imm_tab(e, next);                  /* 다음 rip — 푸시할 값 */
                if (!jf_stk_hole(e, 4u, w, k, TRUE)) { e->len = l0; return 0; }
                g_xs.term_store = TRUE;                        /* §term-smc — 종결자 안의 저장: 꼬리가 표지를 지운다 */
                (void)jem_rip_set_tab[1][(w == 2u) ? 1u : 0u](e, target);
                jit_edge_note(k, ilen, disp, w, fw, FALSE);
            } else {
                if (!jf_stk_hole(e, 3u, w, k, TRUE)) return 0;
                (void)jem_rip_set_tab[0][(w == 2u) ? 1u : 0u](e, 0u);   /* rip ← 팝 값 */
            }
            if (e->fx) e->fx->ends_branch = 1u;                  /* rip 을 정했다 — 블록 끝 */
            (void)cur;
            return (int)p;
        }
    }

    return 0;
  L_f24: ;
    /* ── proc 셸 (몸 = `call proc` 하나): CLI/STI · PUSHF/POPF · AAA/AAS/DAA/DAS — 축(폭 · PE · 연산)이 proc 을 고른다.
     *   그 proc 이 안 구워지면 0. */
    {
        if (!jit_stub_on()) return 0;
        const unsigned pe = (mode & 2u) ? 1u : 0u, spec = (wv == 4u) ? 1u : 0u;
        unsigned ix;
        switch (op) {
        case 0xFA: ix = DSL_OPPROC_CLI_P_BASE + DSL_PROC_CLI_P_IDX(pe); break;
        case 0xFB: ix = DSL_OPPROC_STI_P_BASE + DSL_PROC_STI_P_IDX(pe); break;
        case 0x9C: ix = DSL_OPPROC_PUSHF_P_BASE + DSL_PROC_PUSHF_P_IDX(spec, pe); break;
        case 0x9D: ix = DSL_OPPROC_POPF_P_BASE + DSL_PROC_POPF_P_IDX(spec, pe); break;
        case 0x37: case 0x3F: ix = DSL_OPPROC_BCD_AA_P_BASE + DSL_PROC_BCD_AA_P_IDX((op == 0x37u) ? 0u : 1u, pe); break;
        default:              ix = DSL_OPPROC_BCD_DA_P_BASE + DSL_PROC_BCD_DA_P_IDX((op == 0x27u) ? 0u : 1u, pe); break;
        }
        if (!jit_stkproc_get(ix, g_xlate_mode) || !jf_room(e, JF_NOHOLE)) return 0;
        if (!jf_shell_call(e, k, ix)) return 0;
        if (op == 0xFBu && e->fx) e->fx->sets_shadow = 1u;                        /* STI — 그림자 융합 */
        if (op == 0x9Du && e->fx) { e->fx->opens_window = 1u; e->fx->popf_guard = 1u; }   /* POPF — IF (창) · TF·AC (§popf-guard) */
        return (int)p;
    }

    return 0;
  L_f25: ;
    /* ── 시프트·회전 레지스터: imm (C0/C1 · D0/D1 = 카운트 1) · CL (D2/D3) — 연산 /0../5 /7 (/6 은 위임) ──
     *   imm 은 디코더처럼 & 0x1F 하고 0 이면 아무것도 안 낸다.  바이트 = [66][REX B] C0|C1|D2|D3 /n imm8. */
    {
        const UINT8 modrm = ib[p], sub = (UINT8)((modrm >> 3) & 7u), dst = (UINT8)(modrm & 7u);
        if (sub == 6u) return 0;
        const BOOLEAN cl = (op >= 0xD2u);
        const UINT8 w = (op & 1u) ? wv : 1u;
        if ((modrm >> 6) != 3u) {                             /* [m] — 재료 `op [rsi], imm8 | cl` (RMW · 플래그를 세운다 · CL 은 게스트 ECX 의 집) */
            dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf) || rmo.is_reg) return 0;
            UINT32 cnt = 1u, l2 = p2;
            if (op <= 0xC1u) { if (p2 >= 15u) return 0; cnt = ib[p2] & 0x1Fu; l2 = p2 + 1u; if (!cnt) return (int)l2; }   /* 개수 0 = 아무것도 안 낸다 (접근도 없다) */
            if (!jf_room(e, 0u)) return 0;
            const jlink_material_t *const t_ = JF_SMAT(&g_sm_shift[sub & 7u][jf_wi3(w)][cl ? 1u : 0u],
                if (cl) jmat_shift_m0cl(M, sub, w); else jmat_shift_m0i(M, sub, w, 0u));
            jlink_material_t mi_, mr_;
            const jf_msite_t site = { jmat_imm_off(t_), 1u, 1u, p2 };
            const jlink_material_t *const mb = cl ? t_ : jf_smat_imm(&mi_, &mr_, t_, (UINT8)cnt, 1u, &site, k, e);
            if (!jf_mat_hole(e, mb, &rmo, k, (UINT8)(JIT_MEMF_RMW | JIT_MEMF_LOAD), w, JF_FL, (const jf_msite_t *)0)) return 0;
            return (int)l2;
        }
        UINT32 len = p + 1u, cnt = 1u;
        if (op <= 0xC1u) { if (len >= 15u) return 0; cnt = ib[len] & 0x1Fu; len++; if (!cnt) return (int)len; }   /* 개수 0 = 아무것도 안 낸다 */
        if (!jf_room(e, JF_NOHOLE)) return 0;
        (void)jem_shift_r_tab[sub][cl ? 1u : 0u][(w == 1u) ? 0u : (w == 2u) ? 1u : 2u](e, dst, (UINT8)cnt);   /* emit/reg.jem */
        if (!cl) jf_imm_site(e, k, 0u, 1u, 1u, 0u);   /* 폭 1 즉치 — 자리를 못 믿는다 (`jimp_resolve`) */
        return (int)len;
    }

    return 0;
  L_f26: ;
    /* ── SETcc r8 (0F 90–9F mod 3) — 0F 9x modrm(11, 0, r8) ── */
    {
        const UINT8 cc = (UINT8)(ib[p] & 0xFu), modrm = ib[p + 1u];
        if ((modrm >> 6) != 3u) {                             /* [m] — 재료 `setcc [rsi]` (저장 · 플래그 무관) */
            dmodrm_t rmo; UINT8 regf; UINT32 p2 = p + 1u;
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, 1u, &rmo, &regf) || rmo.is_reg) return 0;
            if (!jf_room(e, 0u)) return 0;
            const jlink_material_t *const md = JF_SMAT(&g_sm_setcc[cc & 15u], jmat_add(M, 0u, 0u, 0x0Fu, (UINT8)(0x90u | cc), 0u, 0u, 0u, 0u, 0u));   /* `setcc [rsi]` */
            if (!jf_mat_hole(e, md, &rmo, k, JIT_MEMF_STORE, 1u, 0u, (const jf_msite_t *)0)) return 0;
            return (int)p2;
        }
        if (!jf_room(e, JF_NOHOLE)) return 0;
        (void)jem_setcc_r_tab[cc](e, (UINT8)(modrm & 7u));   /* emit/reg.jem */
        return (int)(p + 2u);
    }

    return 0;
  L_f27: ;
    /* ── XCHG 레지스터 (86/87 mod 3 · 91–97 = eAX, r) — [66][REX R=목적 B=원천] 86|87 modrm(11, 목적, 원천) ── */
    {
        UINT8 dst, src, w; UINT32 len;
        if (op <= 0x87u) {
            const UINT8 modrm = ib[p];
            if ((modrm >> 6) != 3u) {                     /* XCHG [m], r — 인라인 RMW 재료 `xchg [rsi], 집` (플래그 무관) */
                const UINT8 wm = (op == 0x86u) ? 1u : wv;
                dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
                if (!decode_modrm(ib, &p2, ad32, seg_ovr, wm, &rmo, &regf) || rmo.is_reg) return 0;
                if (!jf_room(e, 0u)) return 0;
                const UINT8 hr = jf_hr(regf, wm);
                const jlink_material_t *const mb = JF_SMAT(&g_sm_xchg[op & 1u][jf_wi3(wm)][hr & 15u],   /* `xchg [rsi], 집` — 폭 2·4 는 REX 0x40|R */
                    jmat_add(M, wm == 2u, (wm != 1u) ? (UINT8)(0x40u | ((hr >> 3) << 2)) : 0u, op, 0u, hr, 0u, 0u, 0u, 0u));
                if (!jf_mat_hole(e, mb, &rmo, k, (UINT8)(JIT_MEMF_RMW | JIT_MEMF_LOAD), wm, 0u, (const jf_msite_t *)0)) return 0;
                return (int)p2;
            }
            dst = (UINT8)(modrm & 7u); src = (UINT8)((modrm >> 3) & 7u); w = (op == 0x86u) ? 1u : wv; len = p + 1u;
        } else { dst = 0u; src = (UINT8)(op & 7u); w = wv; len = p; }
        if (!jf_room(e, JF_NOHOLE)) return 0;
        (void)jem_xchg_rr_tab[(w == 1u) ? 0u : (w == 2u) ? 1u : 2u](e, dst, src);   /* emit/reg.jem */
        return (int)len;
    }

    return 0;
  L_f28: ;
    /* ── CBW (98, 16 비트) · CWDE (98, 32 비트) — 집이 고정이라 바이트도 고정 ── */
    {
        const UINT8 sw = op32 ? 2u : 1u;
        if (!jf_room(e, JF_NOHOLE)) return 0;
        (void)jem_cbw_tab[(sw == 2u) ? 1u : 0u](e);   /* emit/reg.jem */
        return (int)p;
    }

    return 0;
  L_f29: ;
    /* ── CLC/STC/CMC (F8/F9/F5) — 호스트 한 바이트 (잔류 플래그 위에서) ── */
    {
        if (!jf_room(e, JF_NOHOLE)) return 0;
        (void)jem_flagop_tab[(op == 0xF8u) ? 0u : (op == 0xF9u) ? 1u : 2u](e);   /* emit/reg.jem */
        return (int)p;
    }

    return 0;
  L_f30: ;
    /* ── LEA r,[m] (8D) — 집에서 집으로 `lea` 한 방 ──
     *   base·index 가 없으면 `mov 집, disp` · 16 비트 주소 + 32 비트 목적이면 0 확장.  플래그를 안 건드린다. */
    {
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, wv, &rmo, &regf) || rmo.is_reg) return 0;
        if (rmo.shift > 3u || (rmo.base != 0xFFu && rmo.base >= 8u) || (rmo.index != 0xFFu && rmo.index >= 8u)) return 0;
        if (!jf_room(e, 5u)) return 0;
        const unsigned hbv = (rmo.base != 0xFFu), hiv = (rmo.index != 0xFFu), dhi = (g_jit_reg_home[regf] >= 8u);
        const unsigned rex = dhi || (hbv && g_jit_reg_home[rmo.base] >= 8u) || (hiv && g_jit_reg_home[rmo.index] >= 8u);
        const UINT32 h0 = e->len;
        (void)jem_lea_r_tab[(wv == 4u) ? 1u : 0u][rmo.a32 ? 1u : 0u][hbv][hiv][(rmo.disp >= -128 && rmo.disp <= 127) ? 1u : 0u][rex][dhi]
                          (e, regf, rmo.base, rmo.index, rmo.shift, rmo.disp);   /* emit/reg.jem */
        if (e->overflow) return 0;
        jlink_hole_bound_note(5u, e->len - h0);
        g_jlink_res_placed++;
        return (int)p2;
    }

    return 0;
  L_f31: ;
    /* ── IMUL r, r/m (0F AF) · IMUL r, r/m, imm (69/6B) (정의 안 된 플래그 정리 판이 아닐 때) ──
     *   [66][REX R=목적 B=원천] 0F AF modrm(11, 목적, 원천) · 69 modrm imm(w) (6B 는 부호 확장) · 메모리는 그 꼴의 재료 (원천 = [rsi]). */
    {
        const BOOLEAN two = (op == 0x0Fu);
        const UINT32 pm = two ? p + 1u : p;
        const UINT8 modrm = ib[pm], dst = (UINT8)((modrm >> 3) & 7u), w = wv;
        const BOOLEAN mem = (modrm >> 6) != 3u;
        dmodrm_t rmo; __builtin_memset(&rmo, 0, sizeof rmo);
        UINT8 regf; UINT32 p2 = pm;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf)) return 0;
        UINT32 iw = 0, raw = 0, v = 0;
        if (!two) {
            iw = (op == 0x6Bu) ? 1u : w;
            if (p2 + iw > 15u) return 0;
            for (UINT32 q = 0; q < iw; q++) raw |= (UINT32)ib[p2 + q] << (8u * q);
            const UINT32 sbit = 1u << (8u * iw - 1u);
            v = (iw < 4u && (raw & sbit)) ? (raw | ~((sbit << 1) - 1u)) : raw;
        }
        const UINT8 hd = jf_hr(dst, w);
        if (mem) {                                                   /* 재료 `imul 목적, [rsi]` · `imul 목적, [rsi], imm(w)` (6B 는 부호 확장) */
            if (!jf_room(e, 0u)) return 0;
            const jlink_material_t *const t_ = JF_SMAT(&g_sm_imul[two ? 1u : 0u][w == 2u][hd & 15u],     /* REX 0x40|R 를 늘 낸다 */
                jmat_add(M, w == 2u, (UINT8)(0x40u | ((hd >> 3) << 2)), two ? 0x0Fu : 0x69u, two ? 0xAFu : 0u, hd, 0u, 0u, two ? 0u : w, 0u));
            jlink_material_t mi_, mr_;
            const jf_msite_t site = { jmat_imm_off(t_), w, (UINT8)iw, p2 };
            const jlink_material_t *const mb = two ? t_ : jf_smat_imm(&mi_, &mr_, t_, v, w, &site, k, e);
            if (!jf_mat_hole(e, mb, &rmo, k, JIT_MEMF_ALURM, w, JF_FL, (const jf_msite_t *)0)) return 0;
            return (int)(p2 + iw);
        }
        if (!jf_room(e, JF_NOHOLE)) return 0;
        (void)jem_imul_rr_tab[two ? 0u : 1u][(w == 4u) ? 1u : 0u](e, dst, rmo.rm_slot, v);   /* emit/reg.jem — 즉치는 마지막 w 바이트 */
        if (!two) jf_imm_site(e, k, e->len - w, w, (UINT8)iw, p2);
        return (int)(p2 + iw);
    }

    return 0;
  L_f32: ;
    /* ── MOVZX/MOVSX 레지스터 (0F B6/B7/BE/BF) ── */
    {
        const UINT8 op2 = ib[p], modrm = ib[p + 1u];
        if ((modrm >> 6) != 3u) {                                 /* 메모리 — 재료 = `[66] REX 0F op2 집, [rsi]` (폭 = 원천 폭) */
            const UINT8 sw = (op2 == 0xB6u || op2 == 0xBEu) ? 1u : 2u;
            dmodrm_t rmo; UINT8 regf; UINT32 p2 = p + 1u;
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, sw, &rmo, &regf) || rmo.is_reg) return 0;
            if (!jf_room(e, 0u)) return 0;
            const UINT8 hd = jf_hr(regf, wv);
            const jlink_material_t *const mb = JF_SMAT(&g_sm_movzx[((op2 >> 2) & 2u) | (op2 & 1u)][op32 ? 1u : 0u][hd & 15u],
                jmat_add(M, !op32, (UINT8)(0x40u | ((hd >> 3) << 2)), 0x0Fu, op2, hd, 0u, 0u, 0u, 0u));
            if (!jf_mat_hole(e, mb, &rmo, k, JIT_MEMF_LOAD, sw, 0u, (const jf_msite_t *)0)) return 0;
            return (int)p2;
        }
        const UINT8 src = (UINT8)(modrm & 7u), dst = (UINT8)((modrm >> 3) & 7u);
        const BOOLEAN b8 = (op2 == 0xB6u || op2 == 0xBEu), sx = (op2 >= 0xBEu);
        if (!jf_room(e, JF_NOHOLE)) return 0;
        (void)jem_movx_rr_tab[sx ? 1u : 0u][b8 ? 1u : 0u][op32 ? 1u : 0u](e, dst, src);   /* emit/reg.jem */
        return (int)(p + 2u);
    }

    return 0;
  L_f33: ;
    /* ── CMOVcc r, r/m (0F 40–4F) — 원천 → ESI ; mov r8, rsi ; r9 = setcc (안 읽힌다) ; j¬cc 넘김 ;
     *   mov rdi, r8 ; 목적 집 ← edi|di (REG 구멍이라 REX 0x40|B 가 남는다).  메모리 원천은 재료 `mov esi|si, [rsi]` 이고
     *   목적 칸에도 쓴다 (write-through). ── */
    {
        const UINT8 cc = (UINT8)(ib[p] & 0xFu), w = wv;
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p + 1u;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf)) return 0;
        if (e->len + JF_LONG + (rmo.is_reg ? 0u : g_insn_bound_hole[0]) + JIT_INSN_GLUE > e->cap) { g_xs.jf_short = TRUE; return 0; }
        const UINT8 hd = g_jit_reg_home[regf & 7u];
        if (rmo.is_reg)
            (void)jem_home_esi_tab[(w == 4u) ? 2u : 1u](e, g_jit_reg_home[rmo.rm_slot & 7u]);
        else {
            if (!jf_mat_hole_x(e, jf_sm_mov_rm0(w, JR_RSI), &rmo, k, (UINT8)(JIT_MEMF_CMPTST | JIT_MEMF_RES), w, JF_TO_RSI, (const jf_msite_t *)0, *flags_live)) return 0;
            if (w == 2u) (void)jem_zx_esi_tab(e);
        }
        (void)jem_cmov_tail_tab[cc][(w == 2u) ? 1u : 0u][rmo.is_reg ? 0u : 1u]                  /* j¬cc 넘김 · 목적 집 [· 칸] ← 원천 */
            (e, hd, rmo.is_reg ? 0u : (UINT8)(INT8)jit_reg_disp_slot((UINT8)(regf & 7u), FALSE));
        if (e->overflow) return 0;
        return (int)p2;
    }

    return 0;
  L_f34: ;
    /* ── MUL/IMUL/DIV/IDIV r/m (F6/F7 /4–/7) — 누산기·DX 의 집이 곧 호스트 RAX·RDX 다.
     *   MUL·IMUL = 호스트 `mul/imul r/m` 그대로 (레지스터는 REG 구멍이라 폭 2·4 에 REX 0x40|B 가 남는다 · 메모리는 재료 `op [rsi]` —
     *   플래그를 세운다).  DIV·IDIV = proc 셸: 제수 → ESI (0 확장) → parg 0 ; call div1v_p | div1bv_p (#DE 는 proc 안). ── */
    {
        const UINT8 sub = (UINT8)((ib[p] >> 3) & 7u), w = (op & 1u) ? wv : 1u;
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf)) return 0;
        if (sub <= 5u) {
            if (rmo.is_reg) {
                if (!jf_room(e, JF_NOHOLE)) return 0;
                (void)jem_muldiv_r_tab[(w == 1u) ? 0u : (w == 2u) ? 1u : 2u](e, sub, jf_hr(rmo.rm_slot, w));
                return (int)p2;
            }
            if (!jf_room(e, 0u)) return 0;
            if (!jf_mat_hole(e, JF_SMAT(&g_sm_muldiv[sub & 7u][jf_wi3(w)], jmat_muldiv_m0(M, sub, w)), &rmo, k, JIT_MEMF_ALURM, w, JF_FL, (const jf_msite_t *)0)) return 0;
            return (int)p2;
        }
        const unsigned pe = (mode & 2u) ? 1u : 0u, f = (sub == 6u) ? 0u : 1u;
        const unsigned ix = (w == 1u) ? DSL_OPPROC_DIV1BV_P_BASE + DSL_PROC_DIV1BV_P_IDX(0u, f, 0u, pe)
                                      : DSL_OPPROC_DIV1V_P_BASE + DSL_PROC_DIV1V_P_IDX(w == 4u ? 1u : 0u, f, 0u, pe);
        if (!jit_stub_on() || !jit_stkproc_get(ix, g_xlate_mode)) return 0;
        if (rmo.is_reg) {
            if (!jf_room(e, JF_NOHOLE)) return 0;
            (void)jem_home_esi_tab[(w == 1u) ? 0u : (w == 2u) ? 1u : 2u](e, jf_hr(rmo.rm_slot, w));   /* esi = 제수 (0 확장) */
        } else {
            if (!jf_room(e, 0u)) return 0;
            if (!jf_mat_hole_x(e, jf_sm_mov_rm0(w, JR_RSI), &rmo, k, (UINT8)(JIT_MEMF_CMPTST | JIT_MEMF_RES), w, JF_TO_RSI, (const jf_msite_t *)0, *flags_live)) return 0;
        }
        (void)jem_parg0_rsi_tab[(rmo.is_reg || w == 4u) ? 0u : (w == 1u) ? 1u : 2u](e);      /* [메모리 원천은 0 확장] → parg 0 */
        if (!jf_shell_call(e, k, ix)) return 0;
        return (int)p2;
    }

    return 0;
  L_f35: ;
    /* ── LAHF (9F) · SAHF (9E) · SALC (D6) — 누산기의 집이 곧 호스트 RAX 다 (AH = 바이트 자리 4).
     *   LAHF = 플래그를 칸에 앉히고 (SF·ZF·AF·PF·CF | 2) → 바이트 칸 → AH · SAHF = 호스트 `sahf` 그대로 ·
     *   SALC = CF 로 AL ← FF | 00 (바이트 칸을 거친다 · setc 는 안 읽힌다). ── */
    {
        if (!jf_room(e, JF_NOHOLE)) return 0;
        (void)jem_ahf_tab[(op == 0x9Fu) ? 0u : (op == 0x9Eu) ? 1u : 2u](e, flags_live);
        return (int)p;
    }

    return 0;
  L_f36: ;
    /* ── CALL/JMP FAR [m] (FF /3 · /5) — proc 셸 (VM 위임 마스크 FB_FAR 밖).
     *   리얼·V86 + 16 비트: [m16:16] 의 off | sel<<16 → parg 0 (CALL 은 다음 rip → parg 2) ; call callf_rm_p | jmpf_rm_p →
     *   새 IP (16 비트) → rip.  PM(¬V86): 플래그를 칸에 내리고 [m] 의 off → parg 0 · sel | ilen<<16 → parg 1 · 다음 rip → parg 2 ;
     *   올려서 call callf_pm_p | jmpf_pm_p ; 칸에 내렸다 끝에서 올린다. ── */
    {
        const UINT8 rg = (UINT8)((ib[p] >> 3) & 7u);
        if (g_fb_mask & FB_FAR) return 0;
        const BOOLEAN pm = (BOOLEAN)((mode & 2u) && !(mode & 4u));
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, (pm || wv != 2u) ? (UINT8)(wv + 2u) : 4u, &rmo, &regf) || rmo.is_reg) return 0;
        if (!pm && wv != 2u) {                                          /* 리얼·V86 의 32 비트 오퍼랜드 — 겹 꼴 */
            if (!jf_room_n(e, 256u + g_insn_bound_hole[0])) return 0;
            return jf_far_flow(e, flags_live, k, op, wv, p2, p2, 0u, &rmo, rg == 3u) ? (int)p2 : 0;
        }
        if (pm) {
            const unsigned wi = (wv == 4u) ? 1u : 0u;
            const unsigned ix = (rg == 3u) ? DSL_OPPROC_CALLF_PM_P_BASE + DSL_PROC_CALLF_PM_P_IDX(wi, 0u, 1u)
                                           : DSL_OPPROC_JMPF_PM_P_BASE + DSL_PROC_JMPF_PM_P_IDX(wi, 0u, 1u);
            BOOLEAN tst = FALSE;
            if (!jit_stub_on() || !jit_stkproc_get_t(ix, g_xlate_mode, 1, &tst)) return 0;
            UINT8 *const to = jf_proc_to(e, ix);
            if (!to) return 0;
            if (e->len + JF_LONG + g_insn_bound_hole[0] + JIT_INSN_GLUE > e->cap) { g_xs.jf_short = TRUE; return 0; }
            UINT8 fl = *flags_live;
            jb_flush_flags(e, &fl);
            const jlink_material_t *const mb = JF_SMAT(&g_sm_farptr[wv == 4u],
                if (wv == 4u) { jmat_loadzx16_m0(M, JR_R11, 4); jmat_mov_rm0(M, 4u, JR_RSI); }   /* 첫 명령 = movzx r11d, word [rsi+4] */
                else          jmat_mov_rm0(M, 4u, JR_RSI));
            if (!jf_mat_hole_x(e, mb, &rmo, k, (UINT8)(JIT_MEMF_CMPTST | JIT_MEMF_RES), (UINT8)(wv + 2u), (wv == 4u) ? JF_TO_R11 : JF_TO_RSI, (const jf_msite_t *)0, fl)) return 0;
            /* off → parg 0 · sel | ilen<<16 → parg 1 · 다음 rip → parg 2 */
            (void)jem_far_pm_tab[(wv == 4u) ? 1u : 0u](e, p2, g_xlate_rip + (UINT32)g_xlate_cum[k] + p2);
            if (!fl) jb_flags_load(e);
            (void)jem_e8_note_tab(e, to, k);
            if (!fl) { (void)jem_r11_rsi_tab(e); fl = 1u; jb_flush_flags(e, &fl); (void)jem_rsi_r11_tab(e); }
            (void)jem_far_tail_tab[0](e);                                      /* rip ← 반환 ESI */
            if (!fl) { jb_flags_load(e); fl = 1u; }
            *flags_live = fl;
            jf_imm_bad(e);
            if (tst) g_xs.term_store = TRUE;
            if (e->fx) e->fx->ends_branch = 1u;
            if (e->overflow) return 0;
            return (int)p2;
        }
        const unsigned pe = (mode & 2u) ? 1u : 0u;
        const unsigned ix = (rg == 3u) ? DSL_OPPROC_CALLF_RM_P_BASE + DSL_PROC_CALLF_RM_P_IDX(0u, 0u, pe)
                                       : DSL_OPPROC_JMPF_RM_P_BASE + DSL_PROC_JMPF_RM_P_IDX(0u, 0u, pe);
        BOOLEAN tst = FALSE;
        if (!jit_stub_on() || !jit_stkproc_get_t(ix, g_xlate_mode, 1, &tst)) return 0;
        UINT8 *const to = jf_proc_to(e, ix);
        if (!to) return 0;
        if (e->len + JF_LONG + g_insn_bound_hole[0] + JIT_INSN_GLUE > e->cap) { g_xs.jf_short = TRUE; return 0; }
        if (!jf_mat_hole_x(e, jf_sm_mov_rm0(4u, JR_RSI), &rmo, k, (UINT8)(JIT_MEMF_CMPTST | JIT_MEMF_RES), 4u, JF_TO_RSI, (const jf_msite_t *)0, *flags_live)) return 0;
        (void)jem_far_rm_tab[(rg == 3u) ? 1u : 0u](e, g_xlate_rip + (UINT32)g_xlate_cum[k] + p2);   /* off | sel<<16 → parg 0 · (CALL) 다음 rip → parg 2 */
        (void)jem_e8_note_tab(e, to, k);
        (void)jem_far_tail_tab[1](e);                                          /* rip ← 반환 IP (16 비트) */
        if (tst) g_xs.term_store = TRUE;
        if (e->fx) e->fx->ends_branch = 1u;
        if (e->overflow) return 0;
        return (int)p2;
    }

    return 0;
  L_f37: ;
    /* ── BT/BTS/BTR/BTC r, r (0F A3/AB/B3/BB) · r/m, imm8 (0F BA /4–/7) · BSWAP r (0F C8–CF) — 호스트 명령 그대로
     *   (REG 구멍이라 REX 0x40|R|B 가 남는다 · 즉치는 폭 1 이라 자리를 못 믿는다).  BSWAP 폭 2 는 `rol r16, 8`.
     *   메모리 즉치는 재료 `bt* [rsi], imm8` · [m], r 은 비트 색인의 바이트 변위를 EA 에 더한다 (덧셈 레지스터 r9).
     *   ★둘째 바이트를 그대로 내는 꼴이라 받는 옵코드를 여기서 닫는다 — 다른 0F 는 다음 꼴로 간다. ── */
    {
        const UINT8 o2 = ib[p];
        if (o2 >= 0xC8u && o2 <= 0xCFu) {
            if (!jf_room(e, JF_NOHOLE)) return 0;
            (void)jem_bswap_r_tab[op32 ? 0u : 1u](e, g_jit_reg_home[o2 & 7u]);      /* 폭 2 는 `rol r16, 8` */
            return (int)(p + 1u);
        }
        const UINT8 modrm = ib[p + 1u], w = wv;
        if (o2 == 0xBAu) {
            const UINT8 sub = (UINT8)((modrm >> 3) & 7u);
            if (sub < 4u) return 0;
            dmodrm_t rmo; UINT8 regf; UINT32 p2 = p + 1u;
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf) || p2 >= 15u) return 0;
            const UINT8 imm = ib[p2];
            if (rmo.is_reg) {
                if (!jf_room(e, JF_NOHOLE)) return 0;
                (void)jem_rr0f_tab[(w == 2u) ? 1u : 0u][1](e, 0xBAu, sub, g_jit_reg_home[rmo.rm_slot & 7u], imm);
                jf_imm_site(e, k, 0u, 1u, 1u, 0u);
                return (int)(p2 + 1u);
            }
            if (!jf_room(e, 0u)) return 0;
            const jlink_material_t *const t_ = JF_SMAT(&g_sm_bit[sub & 7u][w == 2u], jmat_bit_m0i(M, sub, w, 0u));
            jlink_material_t mi_, mr_;
            const jf_msite_t site = { jmat_imm_off(t_), 1u, 1u, p2 };
            if (!jf_mat_hole(e, jf_smat_imm(&mi_, &mr_, t_, imm, 1u, &site, k, e), &rmo, k, (sub == 4u) ? JIT_MEMF_CMPTST : (UINT8)(JIT_MEMF_RMW | JIT_MEMF_LOAD), w, JF_FL,
                             (const jf_msite_t *)0)) return 0;
            return (int)(p2 + 1u);
        }
        if ((modrm >> 6) != 3u) {                                      /* BT* [m], r */
            dmodrm_t rmo; UINT8 regf; UINT32 p2 = p + 1u;
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf) || rmo.is_reg) return 0;
            const BOOLEAN wr = (o2 != 0xA3u);
            if (e->len + JF_LONG + 2u * g_insn_bound_hole[0] + JIT_INSN_GLUE > e->cap) { g_xs.jf_short = TRUE; return 0; }
            const UINT8 hi = g_jit_reg_home[regf & 7u];
            /* 비트 색인 → esi (폭 2 는 0 확장 뒤 r8 을 부호 확장) · r9 = (색인 & ~(w·8−1)) >> 3 (산술 — 바이트 변위 · 브래킷 안) */
            (void)jem_bt_idx_a_tab[(w == 2u) ? 1u : 0u](e, hi);
            je_eflags_save_n(e);
            (void)jem_bt_idx_b_tab[(w == 2u) ? 1u : 0u](e);
            je_eflags_restore_sahf(e);
            {   if (!jf_mat_hole_xa(e, jf_sm_mov_rm0(w, JR_RSI), &rmo,   /* 읽기 재료 — 원래 값 */ k, (UINT8)(JIT_MEMF_CMPTST | JIT_MEMF_RES | (wr ? 0u : JIT_MEMF_NOVAR)), w, JF_TO_RSI,
                                    (const jf_msite_t *)0, *flags_live, JR_R9)) return 0; }
            (void)jem_bt_tail_tab[(w == 2u) ? 1u : 0u][wr ? 1u : 0u](e, hi, o2);   /* bt* rdi, r11 — 게스트 플래그 (CF) 를 호스트가 낸다 · [r10 = 쓸 값] */
            if (wr) {                                                      /* 지연 쓰기 재료 · 명령 끝 SMC bail */
                if (!jf_mat_hole_xa(e, jf_sm_mov_m0r(w, JR_R10), &rmo, k, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), w, JF_DEFER,
                                    (const jf_msite_t *)0, *flags_live, JR_R9)) return 0;
                jb_bail_if_selfmod_live(e, k);
            }
            if (e->overflow) return 0;
            return (int)p2;
        }
        if (!jf_room(e, JF_NOHOLE)) return 0;
        (void)jem_rr0f_tab[(w == 2u) ? 1u : 0u][0](e, o2, g_jit_reg_home[(modrm >> 3) & 7u], g_jit_reg_home[modrm & 7u], 0u);
        return (int)(p + 2u);
    }

    return 0;
  L_f38: ;
    /* ── SHLD/SHRD r/m, r, imm8 | CL (0F A4/A5 · 0F AC/AD) — 호스트 명령 그대로 (원천은 REG 구멍이라 REX 0x40|R|B 가 남는다 ·
     *   CL 은 게스트 ECX 의 집 · 즉치는 폭 1 이라 자리를 못 믿는다).  메모리는 재료 `shld/shrd [rsi], 원천[, imm8]` (RMW). ── */
    {
        const UINT8 o2 = ib[p], w = wv;
        const BOOLEAN isimm = (o2 == 0xA4u || o2 == 0xACu);
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p + 1u;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf)) return 0;
        if (isimm && p2 >= 15u) return 0;
        const UINT8 imm = isimm ? ib[p2] : 0u, hs = g_jit_reg_home[regf & 7u];
        if (rmo.is_reg) {
            if (!jf_room(e, JF_NOHOLE)) return 0;
            (void)jem_rr0f_tab[(w == 2u) ? 1u : 0u][isimm ? 1u : 0u](e, o2, hs, g_jit_reg_home[rmo.rm_slot & 7u], imm);
            if (isimm) jf_imm_site(e, k, 0u, 1u, 1u, 0u);
            return (int)(p2 + (isimm ? 1u : 0u));
        }
        if (!jf_room(e, 0u)) return 0;
        const jlink_material_t *const t_ = JF_SMAT(&g_sm_shld[((o2 >> 2) & 2u) | (o2 & 1u)][w == 2u][hs & 15u][isimm ? 1u : 0u],   /* `shld|shrd [rsi], 원천[, imm8]` — REX 0x40|R 를 늘 낸다 */
            jmat_add(M, w == 2u, (UINT8)(0x40u | ((hs >> 3) << 2)), 0x0Fu, o2, hs, 0u, 0u, isimm ? 1u : 0u, 0u));
        jlink_material_t mi_, mr_;
        const jf_msite_t site = { jmat_imm_off(t_), 1u, 1u, p2 };
        const jlink_material_t *const mb = isimm ? jf_smat_imm(&mi_, &mr_, t_, imm, 1u, &site, k, e) : t_;
        if (!jf_mat_hole(e, mb, &rmo, k, (UINT8)(JIT_MEMF_RMW | JIT_MEMF_LOAD), w, JF_FL, (const jf_msite_t *)0)) return 0;
        return (int)(p2 + (isimm ? 1u : 0u));
    }

    return 0;
  L_f39: ;
    /* ── AAM (D4 ib) · AAD (D5 ib) — proc 셸: 밑수 → parg 0 (0 확장) ; call bcd_aam_p | bcd_aad_p (#DE 는 proc 안).
     *   즉치는 접힌 값이라 자리를 못 믿는다. ── */
    {
        if (p >= 15u) return 0;
        const unsigned pe = (mode & 2u) ? 1u : 0u;
        const unsigned ix = (op == 0xD5u) ? DSL_OPPROC_BCD_AAD_P_BASE + DSL_PROC_BCD_AAD_P_IDX(0u, 0u, pe)
                                          : DSL_OPPROC_BCD_AAM_P_BASE + DSL_PROC_BCD_AAM_P_IDX(0u, 0u, pe);
        if (!jit_stub_on() || !jit_stkproc_get(ix, g_xlate_mode) || !jf_room(e, JF_NOHOLE)) return 0;
        (void)jem_aam_arg_tab(e, (UINT32)ib[p]);                                 /* 밑수 → parg 0 */
        if (!jf_shell_call(e, k, ix)) return 0;
        jf_imm_bad(e);
        return (int)(p + 1u);
    }

    return 0;
  L_f40: ;
    /* ── LOOPE (E1) · LOOPNE (E0) rel8 — (E)CX −= 1 (주소 폭 · lea 라 플래그 무관) ;
     *   게스트 ZF 가 아니면(E1)·이면(E0) 넘김 ; (E)CX 를 rdi 에 → xchg 로 jrcxz 판정 → taken 팔 = BRANCH_SITE.
     *   r8 의 setcc 는 안 읽힌다. ── */
    {
        if (p + 1u > 15u) return 0;
        const INT32 disp = (INT32)(INT8)ib[p]; p++;
        const UINT8 fw = (mode & 1u) ? 4u : 2u;
        if (!jf_room_n(e, JF_LONG)) return 0;
        (void)jem_loopz_tab[(op == 0xE0u) ? 1u : 0u][ad32 ? 1u : 0u](e);       /* taken 팔 = g_xs.edge_brsite */
        jit_edge_note(k, (UINT8)p, disp, wv, fw, TRUE);
        if (e->fx) e->fx->ends_branch = 1u;
        if (e->overflow) return 0;
        return (int)p;
    }

    return 0;
  L_f41: ;
    /* ── BSF/BSR r, r/m (0F BC/BD) — `bsf|bsr esi, 원천` (ZF ← 원천 == 0) ; `cmovnz 목적, esi`
     *   (원천 0 이면 목적 보존).  메모리는 재료 `bsf|bsr r11d, [rsi]` 뒤 `cmovnz 목적, r11d`.  REG 구멍의 REX 는 남는다. ── */
    {
        const UINT8 o2 = ib[p], w = wv;
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p + 1u;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf)) return 0;
        const UINT8 hd = g_jit_reg_home[regf & 7u];
        UINT8 ir;                                                              /* 인덱스가 실린 호스트 레지스터 */
        if (rmo.is_reg) {
            if (!jf_room(e, JF_NOHOLE)) return 0;
            (void)jem_rr0f_tab[(w == 2u) ? 1u : 0u][0](e, o2, JR_RSI, g_jit_reg_home[rmo.rm_slot & 7u], 0u);   /* bsf|bsr esi, 집 */
            ir = JR_RSI;
        } else {
            if (!jf_room(e, 0u)) return 0;
            if (!jf_mat_hole(e, JF_SMAT(&g_sm_bscan[o2 & 1u][w == 2u], jmat_bscan_rm0(M, o2, w, JR_R11)), &rmo, k, JIT_MEMF_ALURM, w, JF_TO_R11, (const jf_msite_t *)0)) return 0;
            ir = JR_R11;
        }
        (void)jem_rr0f_tab[(w == 2u) ? 1u : 0u][0](e, 0x45u, hd, ir, 0u);        /* cmovnz 목적, esi|r11d */
        if (e->overflow) return 0;
        return (int)p2;
    }

    return 0;
  L_f42: ;
    /* ── CMPXCHG r/m, r (0F B0/B1) · XADD r/m, r (0F C0/C1) — (집 ↔ ESI · r8 = 목적 · r9 = 원천 ·
     *   플래그는 호스트 sub/add 가 낸다).  메모리: XADD = 읽기 둘 + 원천 write-through + 쓰기 · CMPXCHG = 읽기 하나 + 두 팔의
     *   지연 쓰기 (같으면 원천 · 다르면 옛 값 — 누산기에도 쓴다) + 명령 끝 SMC bail. ── */
    {
        const UINT8 o2 = ib[p], w = (o2 & 1u) ? wv : 1u;
        const BOOLEAN xadd = (o2 >= 0xC0u);
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p + 1u;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, w, &rmo, &regf)) return 0;
        const UINT8 rs = (UINT8)(regf & 7u);
        const UINT8 plc = (w == 1u) ? JED_PLC_GPR1 : (w == 2u) ? JED_PLC_GPR2 : JED_PLC_GPR4;
        const unsigned wk = (w == 1u) ? 0u : (w == 2u) ? 1u : 2u;                 /* fe.jem 의 폭 축 (1 · 2 · 4 — 칸 쓰기는 8) */
        if (e->len + JF_LONG + 3u * g_insn_bound_hole[0] + JIT_INSN_GLUE > e->cap) { g_xs.jf_short = TRUE; return 0; }
        const jlink_material_t *const rb = jf_sm_mov_rm0(w, JR_RSI);              /* 읽기 재료 */
        if (rmo.is_reg) {
            const UINT8 rd = (UINT8)(rmo.rm_slot & 7u);
            jf_rd_esi(e, rd, w); (void)jem_mov64_tab[JM_R8][JM_RSI](e);
            jf_rd_esi(e, rs, w); (void)jem_mov64_tab[JM_R9][JM_RSI](e);
            if (xadd) {
                (void)jem_mov64_tab[JM_RDI][JM_R8](e); jf_wr_edi(e, rs, w);
                jf_rd_esi(e, rd, w); (void)jem_mov64_tab[JM_RDI][JM_RSI](e);
                (void)jem_alu_rdi_tab[JM_ADD][wk][JM_R9](e); jf_wr_edi(e, rd, w);
            } else {
                UINT32 s0, s1;
                jf_rd_acc_esi(e, w); (void)jem_mov64_tab[JM_R10][JM_RSI](e); (void)jem_mov64_tab[JM_RDI][JM_R10](e);
                (void)jem_alu_rdi_tab[JM_SUB][wk][JM_R8](e);
                (void)jem_jcc_fwd_tab[0x5u](e, &s0);
                (void)jem_mov64_tab[JM_RDI][JM_R9](e); jf_wr_edi(e, rd, w);
                (void)jem_jmp_fwd_tab(e, &s1);
                je_patch_fwd(e, s0);
                (void)jem_mov64_tab[JM_RDI][JM_R8](e); jf_wr_acc_edi(e, w);
                (void)jem_mov64_tab[JM_RDI][JM_R8](e); jf_wr_edi(e, rd, w);
                je_patch_fwd(e, s1);
            }
        } else if (xadd) {
            /* ★§rmw-fault-order (12-03) — 원천 레지스터는 쓰기 «뒤» 에.  예전엔 원천을 먼저 바꾸고 다시 읽은 뒤 썼다 — 쓰기가
             *   폴트하면 (CoW) 다시 돌 때 바뀐 원천으로 더해 틀린 값을 썼다 (그리고 원천이 EA 에 들면 두 번째 EA 도 틀렸다). */
            if (!jf_mat_hole_x(e, rb, &rmo, k, (UINT8)(JIT_MEMF_CMPTST | JIT_MEMF_RES), w, JF_TO_RSI, (const jf_msite_t *)0, *flags_live)) return 0;
            if (w != 4u) (void)jem_zx32_tab[JM_RSI][(w == 1u) ? 1u : 0u](e);
            (void)jem_mov64_tab[JM_R8][JM_RSI](e);
            jf_rd_esi(e, rs, w); (void)jem_mov64_tab[JM_R9][JM_RSI](e);
            (void)jem_mov64_tab[JM_RDI][JM_R8](e);
            (void)jem_alu_rdi_tab[JM_ADD][wk][JM_R9](e);
            (void)jem_mov64_tab[JM_R10][JM_RDI](e);
            if (!jf_mat_hole_x(e, jf_sm_mov_m0r(w, JR_R10), &rmo, k, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), w, JF_DEFER, (const jf_msite_t *)0, *flags_live)) return 0;
            (void)jem_mov64_tab[JM_RDI][JM_R8](e); jf_wr_edi(e, rs, w);
            (void)jem_st_rdi_tab[wk](e, (UINT8)(INT8)jed_slot_disp((const void *)0, plc, rs));   /* write-through */
            jb_bail_if_selfmod_live(e, k);
        } else {
            if (!jf_mat_hole_x(e, rb, &rmo, k, (UINT8)(JIT_MEMF_CMPTST | JIT_MEMF_RES), w, JF_TO_RSI, (const jf_msite_t *)0, *flags_live)) return 0;
            if (w != 4u) (void)jem_zx32_tab[JM_RSI][(w == 1u) ? 1u : 0u](e);
            (void)jem_mov64_tab[JM_R8][JM_RSI](e);
            jf_rd_esi(e, rs, w); (void)jem_mov64_tab[JM_R9][JM_RSI](e);
            jf_rd_acc_esi(e, w); (void)jem_mov64_tab[JM_R10][JM_RSI](e); (void)jem_mov64_tab[JM_RDI][JM_R10](e);
            (void)jem_alu_rdi_tab[JM_SUB][wk][JM_R8](e);
            UINT32 s0, s1;
            (void)jem_jcc_fwd_tab[0x5u](e, &s0);
            {   if (!jf_mat_hole_x(e, jf_sm_mov_m0r(w, JR_R9), &rmo, k, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), w, JF_DEFER, (const jf_msite_t *)0, *flags_live)) return 0; }
            (void)jem_jmp_fwd_tab(e, &s1);
            je_patch_fwd(e, s0);
            /* ★§rmw-fault-order (12-03) — 쓰기 «먼저», 누산기는 «뒤».  되쓰기가 폴트하면 (fork 뒤 CoW 첫 쓰기) 명령이 다시 돈다 —
             *   누산기를 먼저 바꿔 두면 다시 돌 때 비교가 «같음» 이 되어 원천을 써 버린다 (실측: Debian bash 가 디렉터리 실행에서
             *   glibc rwlock 이 깨져 futex 에서 영영 멈춤).  실기는 폴트한 RMW 의 레지스터를 안 바꾼다. */
            {   if (!jf_mat_hole_x(e, jf_sm_mov_m0r(w, JR_R8), &rmo, k, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), w, JF_DEFER, (const jf_msite_t *)0, *flags_live)) return 0; }
            (void)jem_mov64_tab[JM_RDI][JM_R8](e); jf_wr_acc_edi(e, w);
            (void)jem_st_rdi_tab[wk](e, (UINT8)jit_reg_disp_slot(0u, FALSE));                         /* write-through */
            je_patch_fwd(e, s1);
            jb_bail_if_selfmod_live(e, k);
        }
        if (e->overflow) return 0;
        return (int)p2;
    }

    return 0;
  L_f43: ;
    /* ── INS (6C/6D) · OUTS (6E/6F) — REP 는 «런» proc 셸 (`call ins_run_p | outs_run_p` — OUTS 는 원천 세그먼트가 열쇠).
     *   REP 없으면: 플래그를 칸에 내리고 · esi = 폭 | a32·8 (OUTS: r11 = 원천 세그먼트) · edi = k ·
     *   원소 겹 (IN/OUT ELEM_BAIL) · DF 로 (E)DI|(E)SI ±= 폭 (집 R15|R14 · 칸에도) · (INS 는 SMC bail) · 올림. ── */
    {
        const BOOLEAN in = (op <= 0x6Du);
        const UINT8 sw = (op & 1u) ? wv : 1u, sg = (UINT8)((seg_ovr >= 0) ? seg_ovr : VM_SEG_DS);
        const unsigned wi = (sw == 1u) ? 0u : (sw == 2u) ? 1u : 2u, a = ad32 ? 1u : 0u;
        if (rep) {
            if (!in && sg > 5u) return 0;
            const unsigned ix = in ? DSL_OPPROC_INS_RUN_P_BASE + DSL_PROC_INS_RUN_P_IDX(wi, a, 0u, 0u)
                                   : DSL_OPPROC_OUTS_RUN_P_BASE + DSL_PROC_OUTS_RUN_P_IDX(wi, a, 0u, 0u) * 6u + sg;
            if (!jit_stub_on() || !jit_stkproc_get(ix, g_xlate_mode)) return 0;
            if (!jf_room(e, JF_NOHOLE) || !jf_shell_call(e, k, ix)) return 0;
            return (int)p;
        }
        if (!jf_room_n(e, JF_LONG)) return 0;
        UINT8 fl = *flags_live;
        jb_flush_flags(e, &fl);
        /* 원소 겹 · DF 로 (E)DI|(E)SI ±= 폭 (집 R15|R14 · 칸에도) */
        (void)jem_strio_tab[in ? 1u : 0u][ad32 ? 0u : 1u](e, (UINT32)sw | (ad32 ? 8u : 0u), sg, k,
            (UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(in ? JSTUB_JIT_HELPER_STRIO_IN_ELEM_BAIL : JSTUB_JIT_HELPER_STRIO_OUT_ELEM_BAIL, e->homes_live)),
            sw, (UINT8)jit_reg_disp_slot(in ? 7u : 6u, FALSE));
        if (in) je_bail_if_selfmod(e, k, (UINT64)(UINTN)&g_selfmod_hit);
        if (!fl) { jb_flags_load(e); fl = 1u; }
        *flags_live = fl;
        if (e->overflow) return 0;
        return (int)p;
    }

    return 0;
  L_f44: ;
    /* ── XLAT (D7) — 읽기 구멍 하나: EA = seg:[(E)BX] + 덧셈 레지스터 r8 = AL (0 확장) · 재료 `mov sil, [rsi]` → AL (바이트 칸).
     *   ARPL r/m16, r16 (63) — 리얼·V86 은 #UD 출구가 앞에 선다 (뒤 몸은 닿지 않는다) ·
     *   RPL(목적) < RPL(원천) 이면 목적 RPL ← 원천 RPL · ZF=1 (칸) · 아니면 ZF=0.  메모리 쓰기는 지연 + 명령 끝 SMC bail. ── */
    if (op == 0xD7u) {
        dmodrm_t tb; __builtin_memset(&tb, 0, sizeof tb);
        tb.base = 3u; tb.index = 0xFFu; tb.shift = 0u; tb.disp = 0;
        tb.seg = (UINT8)((seg_ovr >= 0) ? seg_ovr : VM_SEG_DS); tb.a32 = (UINT8)(ad32 ? 1u : 0u);
        if (!jf_room(e, 0u)) return 0;
        (void)jem_rd_acc_esi_tab[0](e);                                           /* esi = AL */
        (void)jem_mov64_tab[JM_R8][JM_RSI](e); (void)jem_zx32_tab[JM_R8][1](e);   /* 덧셈 레지스터 r8 = AL (0 확장) */
        if (!jf_mat_hole_xa(e, jf_sm_mov_rm0(1u, JR_RSI), &tb, k, (UINT8)(JIT_MEMF_CMPTST | JIT_MEMF_RES | JIT_MEMF_NOVAR), 1u, JF_TO_RSI, (const jf_msite_t *)0, *flags_live, JR_R8)) return 0;
        (void)jem_zx32_tab[JM_RSI][1](e);
        (void)jem_mov64_tab[JM_RDI][JM_RSI](e); jf_wr_acc_edi(e, 1u);
        return (int)p;
    }
    if (op == 0x63u) {
        dmodrm_t rmo; UINT8 regf; UINT32 p2 = p;
        if (!decode_modrm(ib, &p2, ad32, seg_ovr, 2u, &rmo, &regf)) return 0;
        if (e->len + JF_LONG + 2u * g_insn_bound_hole[0] + JIT_INSN_GLUE > e->cap) { g_xs.jf_short = TRUE; return 0; }
        UINT8 fl = *flags_live;
        jb_flush_flags(e, &fl);
        if (!(mode & 2u) || (mode & 4u)) {                                 /* #UD */
            je_raise_fault(e, 6u, -1); je_epilogue(e, 0u);
            const UINT32 kat = e->k_at, kv = k | ((g_je_exit_cyc ? g_je_exit_cyc(k, FALSE) : 0u) << JIT_RET_CYC_SHIFT);
            if (kat + 4u <= e->len) __builtin_memcpy(e->buf + kat, &kv, 4);
            e->k_at = 0xFFFFFFFFu;
        }
        if (rmo.is_reg) { jf_rd_esi(e, (UINT8)(rmo.rm_slot & 7u), 2u); }
        else {
            if (!jf_mat_hole_x(e, jf_sm_mov_rm0(2u, JR_RSI), &rmo, k, (UINT8)(JIT_MEMF_CMPTST | JIT_MEMF_RES), 2u, JF_TO_RSI, (const jf_msite_t *)0, fl)) return 0;
            (void)jem_zx32_tab[JM_RSI][0](e);
        }
        (void)jem_mov64_tab[JM_R8][JM_RSI](e);
        jf_rd_esi(e, (UINT8)(regf & 7u), 2u); (void)jem_mov64_tab[JM_R9][JM_RSI](e);
        (void)jem_mov64_tab[JM_RDI][JM_R8](e); (void)jem_and_ri_tab[JM_RDI](e, 0x3u);   /* RPL(목적) */
        (void)jem_mov64_tab[JM_R11][JM_R9](e); (void)jem_and_ri_tab[JM_R11](e, 0x3u);   /* RPL(원천) */
        (void)jem_alu_rdi_tab[JM_CMP][1][JM_R11](e);
        UINT32 s0, s1;
        (void)jem_jcc_fwd_tab[0x3u](e, &s0);                                           /* jae → ZF = 0 */
        (void)jem_mov64_tab[JM_RDI][JM_R8](e); (void)jem_and_ri_tab[JM_RDI](e, 0xFFFCu);
        (void)jem_mov64_tab[JM_R11][JM_R9](e); (void)jem_and_ri_tab[JM_R11](e, 0x3u);
        (void)jem_alu_rdi_tab[JM_OR][2][JM_R11](e);
        if (rmo.is_reg) jf_wr_edi(e, (UINT8)(rmo.rm_slot & 7u), 2u);
        else {
            (void)jem_mov64_tab[JM_R10][JM_RDI](e);
            if (!jf_mat_hole_x(e, jf_sm_mov_m0r(2u, JR_R10), &rmo, k, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), 2u, JF_DEFER, (const jf_msite_t *)0, fl)) return 0;
        }
        jb_flush_flags(e, &fl);
        (void)jem_zf_set_tab[1](e);                                                     /* ZF = 1 */
        (void)jem_jmp_fwd_tab(e, &s1);
        je_patch_fwd(e, s0);
        jb_flush_flags(e, &fl);
        (void)jem_zf_set_tab[0](e);                                                     /* ZF = 0 */
        je_patch_fwd(e, s1);
        if (!rmo.is_reg) je_bail_if_selfmod(e, k, (UINT64)(UINTN)&g_selfmod_hit);
        if (!fl) { jb_flags_load(e); fl = 1u; }
        *flags_live = fl;
        if (e->overflow) return 0;
        return (int)p2;
    }

    return 0;
  L_f45: ;
    /* ── CPUID (0F A2) · INVD/WBINVD (0F 08/09) · CLTS (0F 06) · WRMSR/RDTSC/RDMSR (0F 30/31/32).
     *   모드 게이트: 리얼 = 없음 · V86 = #GP 출구 (뒤 몸은 닿지 않는다) · PM = CPL0 검사 (RDTSC 는 CR4.TSD 일 때만).
     *   몸 = 겹 스텁 (CPUID · MSR · TSC bail) · CLTS = CR0.TS 를 지운 값을 wrcr 겹으로.  WBINVD/INVD 는 몸이 없다. ── */
    {
        const UINT8 o2 = ib[p];
        const BOOLEAN pe = (mode & 2u) != 0u, v86 = (mode & 4u) != 0u;
        if (!jf_room_n(e, JF_LONG + 64u)) return 0;
        UINT8 fl = *flags_live;
        if (o2 == 0x08u || o2 == 0x09u) {                                  /* WBINVD/INVD — 플래그는 산 채로 (괄호 · exit-arm) */
            if (v86) jf_raise_exit(e, 13u, 0, k, TRUE);
            else if (pe) { je_eflags_save_n(e); jf_cpl0_gate(e, k, JR_R8, TRUE); je_eflags_restore_sahf(e); }
            return (int)(p + 1u);
        }
        jb_flush_flags(e, &fl);
        if (o2 == 0xA2u) jf_bail_call(e, k, JSTUB_JIT_HELPER_CPUID_BAIL);
        else if (o2 == 0x31u) {
            if (pe) {
                UINT32 s0, s1;
                (void)jem_tsd_test_tab(e, &s0, &s1);                                  /* CR4.TSD 0 이면 s0 · CPL 0 이면 s1 */
                jf_raise_exit(e, 13u, 0, k, FALSE);
                je_patch_fwd(e, s0); je_patch_fwd(e, s1);
            }
            jf_bail_call(e, k, JSTUB_JIT_HELPER_RDTSC_BAIL);
        } else {                                                            /* RDMSR · WRMSR · CLTS — 같은 게이트 */
            UINT8 cr = JR_R8;
            if (v86) jf_raise_exit(e, 13u, 0, k, FALSE);
            else if (pe) { jf_cpl0_gate(e, k, JR_R8, FALSE); cr = JR_R9; }
            if (o2 == 0x06u) {
                (void)jem_clts_tab[(cr == JR_R9) ? 1u : 0u](e, (UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_HELPER_WRCR_VALUE, e->homes_live)));   /* CR0 & ~TS → wrcr 겹 */
            } else jf_bail_call(e, k, (o2 == 0x32u) ? JSTUB_JIT_HELPER_RDMSR_BAIL : JSTUB_JIT_HELPER_WRMSR_BAIL);
        }
        if (!fl) { jb_flags_load(e); fl = 1u; }
        *flags_live = fl;
        if (e->overflow) return 0;
        return (int)(p + 1u);
    }

    return 0;
  L_f46: ;
    /* ── 시스템 꼴 — jit_fast_gen.inc 의 방출 함수 (특수화 = 폭 · 피연산자 종류 · 모드 문맥 pe·v86).
     *   0F 00 /0 /1 SLDT/STR · /2 /3 LLDT/LTR · /4 /5 VERR/VERW · 0F 01 /0–/3 SGDT/SIDT/LGDT/LIDT (자리 둘: limit [ea] · base [ea+2]) ·
     *   /4 SMSW · /6 LMSW · /7 INVLPG · 0F 02/03 LAR/LSL (PM 은 proc 셸) · 0F 20–23 MOV CR/DR (mod 무시) · 0F AA RSM ·
     *   0F 34/35 SYSENTER/SYSEXIT (RSM 의 겹 · C3) · 0F C7 /1 CMPXCHG8B · 62 BOUND (자리 둘 = 같은 EA, 상한은 덧셈 레지스터) · F4 HLT · UD0/1/2.  디코더 판정: LMSW·INVLPG·MOV CRn,r 는
     *   ends_soft · RSM · HLT 는 no_chain. ── */
    {
        const UINT8 o2 = (op == 0x0Fu) ? ib[p] : 0u;
        const UINT32 pe = (mode & 2u) ? 1u : 0u, v86 = (mode & 4u) ? 1u : 0u;
        jfd_t R; dmodrm_t rmo, hi; UINT8 regf = 0, sl_[3] = { 0, 0, 0 }; UINT32 im_[3] = { 0, 0, 0 }, p2 = p + 1u;
        int ok = -1;
        if (!jf_room_n(e, 512u + 2u * g_insn_bound_hole[0])) { g_xs.jf_short = TRUE; return 0; }
#define JFG_GO(M, i_, ...) (jed_fp_bridge(e, flags_live, jfg_##M##_fp_req[i_], k), R.trap_at = e->len, \
            jfd_finish(e, &R, flags_live, jfg_##M##_tab[i_](e, &R, sl_, im_, ##__VA_ARGS__), jfg_##M##_ripf[i_], jfg_##M##_fp_eff[i_], jfg_##M##_fp_trap[i_]))
#define JFG_GOX(M, i_, IX, ...) (jed_fp_bridge(e, flags_live, jfg_##M##_fp_req[i_], k), R.trap_at = e->len, \
            jfd_finish(e, &R, flags_live, jem_jfg_##M##_tab[i_] IX(e, &R, sl_, im_, ##__VA_ARGS__), jfg_##M##_ripf[i_], jfg_##M##_fp_eff[i_], jfg_##M##_fp_trap[i_]))
#define JFG_INIT(M, i_) (jfd_init(&R, e, k, jfg_##M##_ripf[i_], jfg_##M##_homes[i_]))
#define JFG_REG(o, r) (R.reg[o] = (UINT8)(r), sl_[o] = (UINT8)(r))
        if (op == 0x0Fu && o2 == 0x00u) {
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, 2u, &rmo, &regf)) return 0;
            const UINT8 kd = rmo.is_reg ? (UINT8)LOP_REG : (UINT8)LOP_MEM;
            if (regf <= 1u && (wv == 2u || wv == 4u)) {
                if (rmo.is_reg) {
                    const unsigned i = jfg_sysreg_sxdt_index(wv, LOP_REG);
                    if (regf == 0u) { JFG_INIT(sysreg_sxdt_sldt, i); JFG_REG(0, rmo.rm_slot & 7u); ok = JFG_GOX(sysreg_sxdt_sldt, i, [pe][v86]); }
                    else            { JFG_INIT(sysreg_sxdt_str, i);  JFG_REG(0, rmo.rm_slot & 7u); ok = JFG_GOX(sysreg_sxdt_str, i, [pe][v86]); }
                } else {
                    const unsigned i = jfg_sysreg_sxdt_m_index(2u, LOP_MEM);
                    if (regf == 0u) { JFG_INIT(sysreg_sxdt_m_sldt, i); R.rmo[0] = &rmo; ok = JFG_GOX(sysreg_sxdt_m_sldt, i, [pe][v86]); }
                    else            { JFG_INIT(sysreg_sxdt_m_str, i);  R.rmo[0] = &rmo; ok = JFG_GOX(sysreg_sxdt_m_str, i, [pe][v86]); }
                }
            } else if (regf >= 2u && regf <= 5u) {
                if (regf <= 3u) {
                    const unsigned i = jfg_sysdesc_lxdt_index(2u, kd);
                    if (regf == 2u) { JFG_INIT(sysdesc_lxdt_lldt, i); } else { JFG_INIT(sysdesc_lxdt_ltr, i); }
                    if (rmo.is_reg) JFG_REG(0, rmo.rm_slot & 7u); else R.rmo[0] = &rmo;
                    ok = (regf == 2u) ? JFG_GOX(sysdesc_lxdt_lldt, i, [pe][v86]) : JFG_GOX(sysdesc_lxdt_ltr, i, [pe][v86]);
                } else {
                    const unsigned i = jfg_sysdesc_ver_index(2u, kd);
                    if (regf == 4u) { JFG_INIT(sysdesc_ver_verr, i); } else { JFG_INIT(sysdesc_ver_verw, i); }
                    if (rmo.is_reg) JFG_REG(0, rmo.rm_slot & 7u); else R.rmo[0] = &rmo;
                    ok = (regf == 4u) ? JFG_GOX(sysdesc_ver_verr, i, [pe][v86]) : JFG_GOX(sysdesc_ver_verw, i, [pe][v86]);
                }
            }
        } else if (op == 0x0Fu && o2 == 0x01u) {
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, (regf = (UINT8)((ib[p + 1u] >> 3) & 7u)) >= 6u ? 2u : wv, &rmo, &regf)) return 0;
            if (regf <= 3u && !rmo.is_reg && (wv == 2u || wv == 4u)) {
                hi = rmo; hi.disp += 2;
                if (regf <= 1u) {
                    const unsigned i = jfg_sysreg_sgdt_index(2u, LOP_MEM, LOP_MEM);
                    if (regf == 0u) { JFG_INIT(sysreg_sgdt, i); R.rmo[0] = &rmo; R.rmo[1] = &hi; ok = JFG_GO(sysreg_sgdt, i); }
                    else            { JFG_INIT(sysreg_sidt, i); R.rmo[0] = &rmo; R.rmo[1] = &hi; ok = JFG_GO(sysreg_sidt, i); }
                } else {
                    const unsigned i = jfg_sysreg_ldt_index(wv, LOP_MEM, LOP_MEM);
                    if (regf == 2u) { JFG_INIT(sysreg_ldt_lgdt, i); R.rmo[0] = &rmo; R.rmo[1] = &hi; ok = JFG_GOX(sysreg_ldt_lgdt, i, [pe][v86]); }
                    else            { JFG_INIT(sysreg_ldt_lidt, i); R.rmo[0] = &rmo; R.rmo[1] = &hi; ok = JFG_GOX(sysreg_ldt_lidt, i, [pe][v86]); }
                }
            } else if (regf == 4u && (wv == 2u || wv == 4u)) {
                if (rmo.is_reg) { const unsigned i = jfg_sysreg_smsw_index(wv, LOP_REG); JFG_INIT(sysreg_smsw_smsw, i); JFG_REG(0, rmo.rm_slot & 7u); ok = JFG_GO(sysreg_smsw_smsw, i); }
                else { const unsigned i = jfg_sysreg_smsw_m_index(2u, LOP_MEM); JFG_INIT(sysreg_smsw_m_smsw, i); R.rmo[0] = &rmo; ok = JFG_GO(sysreg_smsw_m_smsw, i); }
            } else if (regf == 6u) {
                const unsigned i = jfg_sysreg_lmsw_index(2u, rmo.is_reg ? (UINT8)LOP_REG : (UINT8)LOP_MEM);
                JFG_INIT(sysreg_lmsw_lmsw, i);
                if (rmo.is_reg) JFG_REG(0, rmo.rm_slot & 7u); else R.rmo[0] = &rmo;
                if ((ok = JFG_GOX(sysreg_lmsw_lmsw, i, [pe][v86])) > 0 && e->fx) e->fx->ends_soft = 1u;
            } else if (regf == 7u && !rmo.is_reg) {
                const unsigned i = jfg_sysreg_invlpg_index(1u, LOP_MEM);
                JFG_INIT(sysreg_invlpg_invlpg, i); R.rmo[0] = &rmo;
                if ((ok = JFG_GOX(sysreg_invlpg_invlpg, i, [pe][v86])) > 0 && e->fx) e->fx->ends_soft = 1u;
            }
        } else if (op == 0x0Fu && (o2 == 0x02u || o2 == 0x03u) && (wv == 2u || wv == 4u)) {
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, 2u, &rmo, &regf)) return 0;
            const UINT8 kd = rmo.is_reg ? (UINT8)LOP_REG : (UINT8)LOP_MEM;
            const unsigned f_ = (o2 == 0x02u) ? 0u : 1u;
            const unsigned ix_ = DSL_OPPROC_SYSDESC_SQV_P_BASE + DSL_PROC_SYSDESC_SQV_P_IDX(wv == 2u ? 0u : 1u, f_, 0u, 0u, 1u);
            const BOOLEAN sh = (BOOLEAN)(pe && !v86 && jit_stub_on() && jit_stkproc_get(ix_, g_xlate_mode));
            const unsigned i = sh ? jfg_sysdesc_sq_s_index(wv, LOP_REG, kd) : jfg_sysdesc_sq_index(wv, LOP_REG, kd);
            if (sh) { if (f_ == 0u) JFG_INIT(sysdesc_sq_s_lar, i); else JFG_INIT(sysdesc_sq_s_lsl, i); }
            else    { if (f_ == 0u) JFG_INIT(sysdesc_sq_lar, i);   else JFG_INIT(sysdesc_sq_lsl, i); }
            JFG_REG(0, regf & 7u);
            if (rmo.is_reg) JFG_REG(1, rmo.rm_slot & 7u); else R.rmo[1] = &rmo;
            if (sh) {                                                    /* proc 셸 — 목표 proc 은 여기서 구워 둔다 (못 구우면 내기 전에 0) */
                R.prc_to = jit_stkproc_target(DSL_OPPROC_SYSDESC_SQV_P_BASE + DSL_PROC_SYSDESC_SQV_P_IDX(wv == 2u ? 0u : 1u, f_, 0u, 0u, 1u), jit_xlate_mode_now());
                if (!R.prc_to || (e->prc_n && *e->prc_n >= JIT_PRC_MAX)) { if (R.prc_to) g_xs.jf_short = TRUE; return 0; }
            }
            ok = sh ? ((f_ == 0u) ? JFG_GOX(sysdesc_sq_s_lar, i, [1u]) : JFG_GOX(sysdesc_sq_s_lsl, i, [1u]))
                    : ((f_ == 0u) ? JFG_GOX(sysdesc_sq_lar, i, [pe][v86]) : JFG_GOX(sysdesc_sq_lsl, i, [pe][v86]));
        } else if (op == 0x0Fu && o2 >= 0x20u && o2 <= 0x23u) {
            if (p + 1u >= 15u) return 0;
            const UINT8 mrm = ib[p + 1u], n = (UINT8)((mrm >> 3) & 7u), rm = (UINT8)(mrm & 7u);
            p2 = p + 2u;
            if (o2 == 0x20u || o2 == 0x22u) {
                const unsigned i = (o2 == 0x20u) ? jfg_sysreg_crrd_index(4u, LOP_REG) : jfg_sysreg_crwr_index(4u, LOP_REG);
                if (n == 1u || n > 4u) return 0;
                if (o2 == 0x20u) {
                    if (n == 0u) JFG_INIT(sysreg_crrd_movcr0, i); else if (n == 2u) JFG_INIT(sysreg_crrd_movcr2, i); else if (n == 3u) JFG_INIT(sysreg_crrd_movcr3, i); else JFG_INIT(sysreg_crrd_movcr4, i);
                    JFG_REG(0, rm);
                    ok = (n == 0u) ? JFG_GOX(sysreg_crrd_movcr0, i, [pe][v86]) : (n == 2u) ? JFG_GOX(sysreg_crrd_movcr2, i, [pe][v86])
                       : (n == 3u) ? JFG_GOX(sysreg_crrd_movcr3, i, [pe][v86]) : JFG_GOX(sysreg_crrd_movcr4, i, [pe][v86]);
                } else {
                    if (n == 0u) JFG_INIT(sysreg_crwr_movcr0, i); else if (n == 2u) JFG_INIT(sysreg_crwr_movcr2, i); else if (n == 3u) JFG_INIT(sysreg_crwr_movcr3, i); else JFG_INIT(sysreg_crwr_movcr4, i);
                    JFG_REG(0, rm);
                    ok = (n == 0u) ? JFG_GOX(sysreg_crwr_movcr0, i, [pe][v86]) : (n == 2u) ? JFG_GOX(sysreg_crwr_movcr2, i, [pe][v86])
                       : (n == 3u) ? JFG_GOX(sysreg_crwr_movcr3, i, [pe][v86]) : JFG_GOX(sysreg_crwr_movcr4, i, [pe][v86]);
                    if (ok > 0 && e->fx) e->fx->ends_soft = 1u;
                }
            } else {
                typedef int (*const drt_t[2][2])(jit_emit_t *, jfd_t *, const UINT8 *, const UINT32 *);   /* [pe][v86] */
                static drt_t *const rd_[8] = { jfg_sysreg_drrd_movdr0_r_seg, jfg_sysreg_drrd_movdr1_r_seg, jfg_sysreg_drrd_movdr2_r_seg, jfg_sysreg_drrd_movdr3_r_seg,
                                              jfg_sysreg_drrd_movdr4_r_seg, jfg_sysreg_drrd_movdr5_r_seg, jfg_sysreg_drrd_movdr6_r_seg, jfg_sysreg_drrd_movdr7_r_seg };
                static drt_t *const wr_[8] = { jfg_sysreg_drwr_movdr0_r_seg, jfg_sysreg_drwr_movdr1_r_seg, jfg_sysreg_drwr_movdr2_r_seg, jfg_sysreg_drwr_movdr3_r_seg,
                                              jfg_sysreg_drwr_movdr4_r_seg, jfg_sysreg_drwr_movdr5_r_seg, jfg_sysreg_drwr_movdr6_r_seg, jfg_sysreg_drwr_movdr7_r_seg };
                static const UINT8 *const rdf_[8] = { jfg_sysreg_drrd_movdr0_ripf, jfg_sysreg_drrd_movdr1_ripf, jfg_sysreg_drrd_movdr2_ripf, jfg_sysreg_drrd_movdr3_ripf,
                                                      jfg_sysreg_drrd_movdr4_ripf, jfg_sysreg_drrd_movdr5_ripf, jfg_sysreg_drrd_movdr6_ripf, jfg_sysreg_drrd_movdr7_ripf };
                static const UINT8 *const wrf_[8] = { jfg_sysreg_drwr_movdr0_ripf, jfg_sysreg_drwr_movdr1_ripf, jfg_sysreg_drwr_movdr2_ripf, jfg_sysreg_drwr_movdr3_ripf,
                                                      jfg_sysreg_drwr_movdr4_ripf, jfg_sysreg_drwr_movdr5_ripf, jfg_sysreg_drwr_movdr6_ripf, jfg_sysreg_drwr_movdr7_ripf };
                const BOOLEAN rd = (o2 == 0x21u);
                const UINT8 rf = (rd ? rdf_ : wrf_)[n][0];
                jfd_init(&R, e, k, rf, 1u); JFG_REG(0, rm);
                ok = jfd_finish(e, &R, flags_live, (*(rd ? rd_ : wr_)[n])[pe][v86](e, &R, sl_, im_), rf, JLINK_FPE_KEEP, 0u);
            }
        } else if (op == 0x0Fu && (o2 == 0x0Bu || o2 == 0xB9u || o2 == 0xFFu)) {
            p2 = p + 1u;
            ok = jf_ud(e, flags_live, k, wv, p2);
        } else if (op == 0xF4u) {                                            /* HLT — 겹이 기다리고 새 rip 을 값으로 낸다 · 디코더 판정 no_chain */
            p2 = p;
            const unsigned i = jfg_hlt_index(4u);
            JFG_INIT(hlt, i); R.ilen = (UINT8)p2;
            if ((ok = JFG_GOX(hlt, i, [pe][v86], g_xlate_rip + (UINT32)g_xlate_cum[k] + p2)) > 0 && e->fx) e->fx->no_chain = 1u;
        } else if (op == 0x0Fu && (o2 == 0xAAu || o2 == 0x34u || o2 == 0x35u)) {   /* RSM · SYSENTER · SYSEXIT (C3) — 겹 하나 · 즉치 = ilen | 종류<<8 */
            p2 = p + 1u;
            const unsigned i = jfg_flow_rsm_index(wv, LOP_IMM, TRUE);
            JFG_INIT(flow_rsm_rsm, i); R.ilen = (UINT8)p2; im_[0] = p2 | ((o2 == 0x34u) ? 0x100u : (o2 == 0x35u) ? 0x200u : 0u);
            if ((ok = JFG_GO(flow_rsm_rsm, i, g_xlate_rip + (UINT32)g_xlate_cum[k] + p2)) > 0 && e->fx) e->fx->no_chain = 1u;
        } else if (op == 0x0Fu && o2 == 0xC7u) {
            if (p + 1u >= 15u || (ib[p + 1u] >> 6) == 3u || ((ib[p + 1u] >> 3) & 7u) != 1u) return 0;
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, 4u, &rmo, &regf) || rmo.is_reg) return 0;
            const unsigned i = jfg_cmpxchg8b_index(8u, LOP_MEM);
            JFG_INIT(cmpxchg8b, i); R.rmo[0] = &rmo; ok = JFG_GO(cmpxchg8b, i);
        } else if (op == 0x62u && (wv == 2u || wv == 4u)) {
            p2 = p;
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, wv, &rmo, &regf) || rmo.is_reg) return 0;
            const unsigned i = jfg_bound_index(wv, LOP_REG, LOP_MEM);
            JFG_INIT(bound, i); JFG_REG(0, regf & 7u); R.rmo[1] = &rmo; R.rmo[2] = &rmo; ok = JFG_GO(bound, i);
        }
#undef JFG_GO
#undef JFG_GOX
#undef JFG_INIT
#undef JFG_REG
        if (ok < 0) return 0;
        if (!ok || e->overflow) return 0;
        return (int)p2;
    }

    return 0;
  L_f47: ;
    /* ── MMX/SSE «실리콘 위임» · FXSAVE/FXRSTOR · MMX GPR 폼 — jit_fast_gen.inc 의 방출 함수 (simd · x87ctl_fxsr).
     *   필수 접두 = 66/F3/F2 (F2/F3 가 66 보다 우선).  즉치 = 명령 바이트 그대로 (`[pfx] 0F op2 ModRM` — mem 폼은 ModRM 을 [rsi]
     *   (MMX) · [rax] (SSE) 로 고쳐서) + imm8 은 둘째 즉치.  문맥 = CS.D (rip 폭).  FXRSTOR 는 CW 를 쓴다 → ends_soft. ── */
    {
        const UINT8 o2 = ib[p];
        const UINT32 q = p + 1u, cr = g_xlate_rip + (UINT32)g_xlate_cum[k];
        const UINT8 rw = (mode & 1u) ? 4u : 2u;
        jfd_t R; dmodrm_t rmo; UINT8 regf = 0, sl_[3] = { 0, 0, 0 }; UINT32 im_[3] = { 0, 0, 0 }, p2 = q;
        int ok = -1;
        UINT8 mmxng_ = 0u;                                    /* §c1-simd-guard — 게이트 없는 MMX 폼인가 */
        if (!jf_room_n(e, 512u + 2u * g_insn_bound_hole[0])) { g_xs.jf_short = TRUE; return 0; }
#define JFG_GO(M, i_, ...) (jed_fp_bridge_simd(e, flags_live, jfg_##M##_fp_req[i_], k, mmxng_), R.trap_at = e->len, \
            jfd_finish(e, &R, flags_live, jfg_##M##_tab[i_](e, &R, sl_, im_, ##__VA_ARGS__), jfg_##M##_ripf[i_], jfg_##M##_fp_eff[i_], jfg_##M##_fp_trap[i_]))
#define JFG_INIT(M, i_) (jfd_init(&R, e, k, jfg_##M##_ripf[i_], jfg_##M##_homes[i_]))
        if (!rep && !opsz && o2 == 0xAEu && q < 15u && (ib[q] >> 6) != 3u && (((ib[q] >> 3) & 7u) <= 3u || ((ib[q] >> 3) & 7u) == 7u)) {   /* FXSAVE · FXRSTOR · §c2-mxcsr LDMXCSR · STMXCSR · §clflush CLFLUSH */
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, 2u, &rmo, &regf) || rmo.is_reg) return 0;
            const UINT32 insn = 0x0Fu | (0xAEu << 8) | ((UINT32)ib[q] << 16);
            const unsigned i = jfg_x87ctl_fxsr_index(4u, LOP_IMM, LOP_MEM, TRUE);
            JFG_INIT(x87ctl_fxsr_fxsr, i); im_[0] = insn; R.imm0 = insn; R.rmo[1] = &rmo;
            if ((ok = JFG_GO(x87ctl_fxsr_fxsr, i)) > 0 && e->fx) e->fx->ends_soft = 1u;
            return (ok > 0 && !e->overflow) ? (int)p2 : 0;
        }
        if (!rep && !opsz && q < 15u && (o2 == 0x6Eu || o2 == 0x7Eu || o2 == 0xC4u || o2 == 0xC5u || o2 == 0xD7u)) {
            const UINT8 mrm = ib[q];
            const BOOLEAN rgp = (mrm >> 6) == 3u, im8 = (o2 == 0xC4u || o2 == 0xC5u), gdst = (o2 == 0xC5u || o2 == 0xD7u);
            BOOLEAN g = TRUE; UINT8 k0 = LOP_REG;
            if (gdst) { if (!rgp) g = FALSE; else { R.reg[0] = (UINT8)((mrm >> 3) & 7u); p2 = q + 1u; } }
            else if (rgp) { R.reg[0] = (UINT8)(mrm & 7u); p2 = q + 1u; }
            else if (decode_modrm(ib, &p2, ad32, seg_ovr, (o2 == 0xC4u) ? 2u : 4u, &rmo, &regf)) k0 = LOP_MEM;
            else g = FALSE;
            if (g && im8 && p2 >= 15u) g = FALSE;
            if (g) {
                const UINT8 reg0 = R.reg[0];
                const UINT8 m2 = gdst ? (UINT8)(0xC0u | (6u << 3) | (mrm & 7u)) : (UINT8)(0xC0u | (mrm & 0x38u) | 6u);
                const UINT32 insn = 0x0Fu | ((UINT32)o2 << 8) | ((UINT32)m2 << 16) | (im8 ? ((UINT32)ib[p2] << 24) : 0u);
                const UINT8 wg = (o2 == 0xC4u) ? 2u : 4u;
                /* ★§movd-guard — §movd-res 의 레지스터 꼴 (MOVD mm,r32 · MOVD r32,mm · PMOVMSKB r32,mm = simdg_in/out sp0) 은
                 *   게이트 겹이 없고 «블록 FP 프롤로그 가드» (EM → #UD · TS → #NM) 에 기댄다 (gen.jem 머리말).  그 가드는 `mmxng_`
                 *   로만 서는데 이 갈래는 안 세웠다 — CR0.TS=1 에서 #NM 없이 돌아 Win98 의 게으른 FPU 전환이 MOVD 결과를
                 *   다음 MMX 명령의 #NM 처리기 FRSTOR 로 덮었다 (DH4PK 패널 오버레이 채우기 색이 직전 색: 0167:BAAAF58B
                 *   `movd mm0,eax` → `punpcklwd` 의 #NM · 2026-12-01).  PINSRW/PEXTRW · 메모리 꼴은 자기 게이트를 부른다. */
                if (k0 == LOP_REG && (o2 == 0x6Eu || o2 == 0x7Eu || o2 == 0xD7u)) mmxng_ = 1u;
#define JFG_SG(M, F) do { const unsigned i = F(wg, k0, LOP_IMM, TRUE); JFG_INIT(M, i); R.reg[0] = reg0; sl_[0] = reg0; \
                          if (k0 == LOP_MEM) { R.rmo[0] = &rmo; } im_[1] = insn; R.imm0 = insn; ok = JFG_GO(M, i); } while (0)
                if (o2 == 0x6Eu)      JFG_SG(simdg_in_simdgi, jfg_simdg_in_index);
                else if (o2 == 0xC4u) JFG_SG(simdg_in16_simdgi, jfg_simdg_in16_index);
                else if (o2 == 0xC5u) JFG_SG(simdg_out4_simdgo, jfg_simdg_out4_index);
                else                  JFG_SG(simdg_out_simdgo, jfg_simdg_out_index);
#undef JFG_SG
                return (ok > 0 && !e->overflow) ? (int)(p2 + (im8 ? 1u : 0u)) : 0;
            }
        }
        /* ── ★§c2-gpr · §c2-flags — SSE 의 GPR 칸 · EFLAGS 결과 폼 (simdxg).  GPR 은 ESI 로 갈아 끼운다 (원천은 내려진 슬롯에서
         *   싣고 결과는 슬롯에 쓴다) · mem 은 [rax] (레시피 9).  sp 는 gen.jem jfg_simdxg 머리말. ── */
        if (q < 15u) {
            const UINT8 pfx = repne ? 0xF2u : (rep ? 0xF3u : (opsz ? 0x66u : 0u));
            const UINT8 mrm = ib[q], rmf = (UINT8)(mrm & 7u), rgf = (UINT8)((mrm >> 3) & 7u);
            const BOOLEAN rg = (mrm >> 6) == 3u;
            int sp = -1; UINT8 gpr = 0, nb = 0, b_[4]; BOOLEAN i8 = FALSE;
            if (pfx) b_[nb++] = pfx;
            b_[nb++] = 0x0Fu; b_[nb++] = o2;
            if (rg && ((pfx == 0x66u && (o2 == 0x6Eu || o2 == 0xC4u)) || ((pfx == 0xF3u || pfx == 0xF2u) && o2 == 0x2Au))) {
                gpr = rmf; i8 = (o2 == 0xC4u); sp = i8 ? 1 : 0;                                   /* xmm ← r32 */
                b_[nb++] = (UINT8)(0xC0u | (mrm & 0x38u) | 6u);
            } else if (rg && pfx == 0x66u && o2 == 0x7Eu) {
                gpr = rmf; sp = 2; b_[nb++] = (UINT8)(0xC0u | (mrm & 0x38u) | 6u);              /* MOVD r32, xmm */
            } else if (rg && ((pfx == 0x66u && (o2 == 0xD7u || o2 == 0xC5u || o2 == 0x50u)) ||
                              ((pfx == 0xF3u || pfx == 0xF2u) && (o2 == 0x2Cu || o2 == 0x2Du)) || (!pfx && o2 == 0x50u))) {
                gpr = rgf; i8 = (o2 == 0xC5u); sp = !pfx ? 4 : (i8 ? 3 : 2);                       /* r32 ← xmm */
                b_[nb++] = (UINT8)(0xC0u | (6u << 3) | rmf);
            } else if (!rg && (pfx == 0xF3u || pfx == 0xF2u) && (o2 == 0x2Cu || o2 == 0x2Du)) {
                gpr = rgf; sp = 7; b_[nb++] = (UINT8)(6u << 3);                                   /* r32 ← m32/m64 · [rax] */
            } else if ((pfx == 0u || pfx == 0x66u) && (o2 == 0x2Eu || o2 == 0x2Fu)) {
                if (rg) { sp = pfx ? 6 : 5; b_[nb++] = mrm; }
                else    { sp = pfx ? 9 : 8; b_[nb++] = (UINT8)(mrm & 0x38u); }                   /* [rax] */
            }
            if (sp >= 0) {
                UINT32 insn = 0;
                p2 = rg ? q + 1u : q;                                                             /* decode_modrm 은 ModRM 자리에서 */
                if (!rg && !decode_modrm(ib, &p2, ad32, seg_ovr, 8u, &rmo, &regf)) return 0;
                if (i8 && p2 >= 15u) return 0;
                for (UINT32 t = 0; t < nb; t++) insn |= (UINT32)b_[t] << (8u * t);
                JFG_INIT(simdxg, (unsigned)sp);
                R.reg[0] = gpr; im_[0] = insn; R.imm0 = insn;
                if (i8) im_[1] = ib[p2];
                if (!rg) R.rmo[1] = &rmo;
                ok = JFG_GO(simdxg, (unsigned)sp, cr, rw);
                return (ok > 0 && !e->overflow) ? (int)(p2 + (i8 ? 1u : 0u)) : 0;
            }
        }
        if (q < 15u) {
            const UINT8 pfx = repne ? 0xF2u : (rep ? 0xF3u : (opsz ? 0x66u : 0u));
            const UINT8 mrm = (o2 == 0x77u) ? 0xC0u : ib[q];
            BOOLEAN xmm, im8;
            if (!jit_simd_op_form(pfx, o2, mrm, &xmm, &im8)) return 0;
            const BOOLEAN mem = (o2 != 0x77u) && (mrm >> 6) != 3u;
            if (o2 != 0x77u && !decode_modrm(ib, &p2, ad32, seg_ovr, 8u, &rmo, &regf)) return 0;
            if (im8 && p2 >= 15u) return 0;
            UINT8 b_[4]; UINT32 nb = 0, insn = 0;
            if (pfx) b_[nb++] = pfx;
            b_[nb++] = 0x0Fu; b_[nb++] = o2;
            /* ★§sse-fast — 빠른 꼴 (sf_) 판정을 ModRM 앞에서: 빠른 SSE 메모리 꼴 (§sse-mem) 은 MMX 처럼 [rsi] (포인터가 RSI · RAX 는 집) */
            const unsigned sf_ = (!g_xmm_check && !g_xmm_nores) ? 1u : 0u;
            if (o2 != 0x77u) b_[nb++] = mem ? (UINT8)((mrm & 0x38u) | (((xmm || pfx) && !sf_) ? 0u : 6u)) : mrm;
            for (UINT32 t = 0; t < nb; t++) insn |= (UINT32)b_[t] << (8u * t);
            im_[0] = insn;
            mmxng_ = (UINT8)(o2 == 0x77u || (!pfx && !xmm));   /* simd_n · simdr_n · EMMS — DSL §mmx-nogate */
            /* ★§sse-fast — SSE (xmm 또는 접두 폼) 은 빠른 꼴 (sp1 · sf_ 는 위): 명령마다 C 게이트·진입·퇴장 대신 `xmm_res` 한 칸.
             *   진단 노브 (XMM_CHECK · XMM_RES=0) 는 진입·퇴장 겹 안에서 일하므로 켜면 옛 꼴. */
#define JFG_SM(M, I) do { const unsigned i = (I); JFG_INIT(M, i); im_[0] = insn; R.imm0 = insn; \
                          if (mem) { R.rmo[1] = &rmo; if (im8) im_[2] = ib[p2]; } else if (im8) im_[1] = ib[p2]; \
                          ok = JFG_GO(M, i, cr, rw); } while (0)
            if (o2 == 0x77u) JFG_SM(simdr_2, jfg_simdr_2_index((UINT8)nb, LOP_IMM, TRUE));
            else if (mem) {
                if (im8) { if (pfx) JFG_SM(simd_pi, sf_ + 0u * jfg_simd_pi_index((UINT8)nb, LOP_IMM, LOP_MEM, LOP_IMM, TRUE));
                           else if (xmm) JFG_SM(simd_si, sf_ + 0u * jfg_simd_si_index((UINT8)nb, LOP_IMM, LOP_MEM, LOP_IMM, TRUE));
                           else JFG_SM(simd_ni, jfg_simd_ni_index((UINT8)nb, LOP_IMM, LOP_MEM, LOP_IMM, TRUE)); }
                else     { if (pfx) JFG_SM(simd_p, sf_ + 0u * jfg_simd_p_index((UINT8)nb, LOP_IMM, LOP_MEM, TRUE));
                           else if (xmm) JFG_SM(simd_s, sf_ + 0u * jfg_simd_s_index((UINT8)nb, LOP_IMM, LOP_MEM, TRUE));
                           else JFG_SM(simd_n, jfg_simd_n_index((UINT8)nb, LOP_IMM, LOP_MEM, TRUE)); }
            } else {
                if (im8) { if (pfx) JFG_SM(simdr_pi, sf_ + 0u * jfg_simdr_pi_index((UINT8)nb, LOP_IMM, LOP_IMM, TRUE));
                           else if (xmm) JFG_SM(simdr_si, sf_ + 0u * jfg_simdr_si_index((UINT8)nb, LOP_IMM, LOP_IMM, TRUE));
                           else JFG_SM(simdr_ni, jfg_simdr_ni_index((UINT8)nb, LOP_IMM, LOP_IMM, TRUE)); }
                else     { if (pfx) JFG_SM(simdr_p, sf_ + 0u * jfg_simdr_p_index((UINT8)nb, LOP_IMM, TRUE));
                           else if (xmm) JFG_SM(simdr_s, sf_ + 0u * jfg_simdr_s_index((UINT8)nb, LOP_IMM, TRUE));
                           else JFG_SM(simdr_n, jfg_simdr_n_index((UINT8)nb, LOP_IMM, TRUE)); }
            }
#undef JFG_SM
            return (ok > 0 && !e->overflow) ? (int)(p2 + (im8 ? 1u : 0u)) : 0;
        }
#undef JFG_GO
#undef JFG_GOX
#undef JFG_INIT
        return 0;
    }

    return 0;
  L_f48: ;
    /* ── x87 — jit_fast_gen.inc 의 방출 함수 (x87ctl · x87 · flow_ud).  순서 = 디코더: FNSTCW/FNSTSW m (D9/DD /7) · FNSTSW AX (DF E0) ·
     *   env (D9/DD /4 /6 — CW 를 쓴다 → ends_soft) · FLDCW (D9 /5 → ends_soft) · 자리 없는 넷 (DB E0–E4 · 9B — FNINIT → ends_soft) ·
     *   reg 폼 (예약 = #UD · PLAIN / FCMOV / FCOMI) · mem 폼 (정본 폼 표 — ModRM 은 [rsi] 로 고쳐 싣는다).  PM 축(PE ∧ ¬VM)의 CW/SW
     *   저장·적재는 «바로 실행» 판 (`_n`). ── */
    {
        if (p >= 15u) return 0;
        const UINT32 cr = g_xlate_rip + (UINT32)g_xlate_cum[k];
        const UINT8 rw = (mode & 1u) ? 4u : 2u, modrm = ib[p];
        const BOOLEAN pm = (mode & JIT_MODE_PE) && !(mode & JIT_MODE_VM);
        jfd_t R; dmodrm_t rmo; UINT8 regf = 0, sl_[3] = { 0, 0, 0 }; UINT32 im_[3] = { 0, 0, 0 }, p2 = p;
        int ok = -1;
        if (!jf_room_n(e, 512u + 2u * g_insn_bound_hole[0])) { g_xs.jf_short = TRUE; return 0; }
#define JFG_GO(M, i_, ...) (jed_fp_bridge(e, flags_live, jfg_##M##_fp_req[i_], k), R.trap_at = e->len, \
            jfd_finish(e, &R, flags_live, jfg_##M##_tab[i_](e, &R, sl_, im_, ##__VA_ARGS__), jfg_##M##_ripf[i_], jfg_##M##_fp_eff[i_], jfg_##M##_fp_trap[i_]))
#define JFG_INIT(M, i_) (jfd_init(&R, e, k, jfg_##M##_ripf[i_], jfg_##M##_homes[i_]))
        const UINT8 mo = (UINT8)(modrm >> 6), rg = (UINT8)((modrm >> 3) & 7u);
        if (op == 0x9Bu) {
            const unsigned i = jfg_x87ctl_nul_index(0u);
            JFG_INIT(x87ctl_nul_fwait, i); ok = JFG_GO(x87ctl_nul_fwait, i);
            return (ok > 0 && !e->overflow) ? (int)p : 0;
        }
        const BOOLEAN ax = (op == 0xDFu && modrm == 0xE0u), stm = (mo != 3u && rg == 7u && (op == 0xD9u || op == 0xDDu));
        if (ax || stm) {                                                     /* FNSTCW / FNSTSW */
            UINT8 kd = LOP_REG;
            if (ax) { p2 = p + 1u; }
            else { if (!decode_modrm(ib, &p2, ad32, seg_ovr, 2u, &rmo, &regf) || rmo.is_reg) return 0; kd = LOP_MEM; }
            const unsigned i = jfg_x87ctl_st_index(2u, kd);
#define JFG_ST(M) do { JFG_INIT(M, i); if (ax) { R.reg[0] = 0u; sl_[0] = 0u; } else R.rmo[0] = &rmo; ok = JFG_GO(M, i); } while (0)
            if (op == 0xD9u) { if (pm) JFG_ST(x87ctl_st_fnstcw_n); else JFG_ST(x87ctl_st_fnstcw); }
            else             { if (pm) JFG_ST(x87ctl_st_fnstsw_n); else JFG_ST(x87ctl_st_fnstsw); }
#undef JFG_ST
            return (ok > 0 && !e->overflow) ? (int)p2 : 0;
        }
        if ((op == 0xD9u || op == 0xDDu) && mo != 3u && (rg == 4u || rg == 6u)) {   /* FLDENV/FNSTENV · FRSTOR/FNSAVE */
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, 2u, &rmo, &regf) || rmo.is_reg) return 0;
            const UINT32 insn = (UINT32)op | ((UINT32)modrm << 8) | ((UINT32)wv << 16);
            const unsigned i = jfg_x87ctl_env_index(4u, LOP_IMM, LOP_MEM, TRUE);
            JFG_INIT(x87ctl_env_x87env, i); im_[0] = insn; R.imm0 = insn; R.rmo[1] = &rmo;
            if ((ok = JFG_GO(x87ctl_env_x87env, i)) > 0 && e->fx) e->fx->ends_soft = 1u;
            return (ok > 0 && !e->overflow) ? (int)p2 : 0;
        }
        if (op == 0xD9u && mo != 3u && rg == 5u) {                           /* FLDCW m16 */
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, 2u, &rmo, &regf) || rmo.is_reg) return 0;
            const unsigned i = jfg_x87ctl_ld_index(2u, LOP_MEM);
            if (pm) { JFG_INIT(x87ctl_ld_fldcw_n, i); R.rmo[0] = &rmo; ok = JFG_GO(x87ctl_ld_fldcw_n, i); }
            else    { JFG_INIT(x87ctl_ld_fldcw, i);   R.rmo[0] = &rmo; ok = JFG_GO(x87ctl_ld_fldcw, i); }
            if (ok > 0 && e->fx) e->fx->ends_soft = 1u;
            return (ok > 0 && !e->overflow) ? (int)p2 : 0;
        }
        if (op == 0xDBu && modrm >= 0xE0u && modrm <= 0xE4u) {                /* FENI · FDISI · FNCLEX · FNINIT · FSETPM */
            const unsigned i = jfg_x87ctl_nul_index(0u);
            switch (modrm) {
            case 0xE0u: JFG_INIT(x87ctl_nul_feni, i);   ok = JFG_GO(x87ctl_nul_feni, i); break;
            case 0xE1u: JFG_INIT(x87ctl_nul_fdisi, i);  ok = JFG_GO(x87ctl_nul_fdisi, i); break;
            case 0xE2u: JFG_INIT(x87ctl_nul_fnclex, i); ok = JFG_GO(x87ctl_nul_fnclex, i); break;
            case 0xE3u: JFG_INIT(x87ctl_nul_fninit, i); ok = JFG_GO(x87ctl_nul_fninit, i); if (ok > 0 && e->fx) e->fx->ends_soft = 1u; break;
            default:    JFG_INIT(x87ctl_nul_fsetpm, i); ok = JFG_GO(x87ctl_nul_fsetpm, i); break;
            }
            return (ok > 0 && !e->overflow) ? (int)(p + 1u) : 0;
        }
        if (mo == 3u) {                                                      /* reg 폼 */
            if (x87_reg_is_ud(op, modrm)) return jf_ud(e, flags_live, k, wv, p + 1u) ? (int)(p + 1u) : 0;
            const x87_regclass_t rc = x87_reg_class(op, modrm);
            if (rc == X87RC_NONE) return 0;
            im_[0] = (UINT32)op | ((UINT32)modrm << 8);
            if (rc == X87RC_FCMOV)      { const unsigned i = jfg_x87cc_index(2u, LOP_IMM, TRUE);  JFG_INIT(x87cc, i);  R.imm0 = im_[0]; ok = JFG_GO(x87cc, i, cr, rw); }
            else if (rc == X87RC_FCOMI) { const unsigned i = jfg_x87cmp_index(2u, LOP_IMM, TRUE); JFG_INIT(x87cmp, i); R.imm0 = im_[0]; ok = JFG_GO(x87cmp, i, cr, rw); }
            else                        { const unsigned i = jfg_x87r_index(2u, LOP_IMM, TRUE);   JFG_INIT(x87r, i);   R.imm0 = im_[0]; ok = JFG_GO(x87r, i, cr, rw); }
            return (ok > 0 && !e->overflow) ? (int)(p + 1u) : 0;
        }
        {                                                                    /* mem 폼 */
            UINT32 len = 0; BOOLEAN store = FALSE;
            if (!jit_x87_mem_form(op, modrm, &len, &store)) return 0;
            if (!decode_modrm(ib, &p2, ad32, seg_ovr, (UINT8)len, &rmo, &regf)) return 0;
            const UINT8 fpm = (UINT8)((modrm & 0x38u) | 0x06u);
            const unsigned i = jfg_x87m_index(2u, LOP_IMM, LOP_MEM, LOP_IMM, TRUE);
            JFG_INIT(x87m, i);
            im_[0] = (UINT32)op | ((UINT32)fpm << 8); im_[2] = (UINT32)op | ((UINT32)modrm << 8);
            R.imm0 = im_[0]; R.rmo[1] = &rmo;
            ok = JFG_GO(x87m, i, cr, rw);
            return (ok > 0 && !e->overflow) ? (int)p2 : 0;
        }
#undef JFG_GO
#undef JFG_GOX
#undef JFG_INIT
    }
    return 0;
}
