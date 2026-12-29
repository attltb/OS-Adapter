/* ── 링커의 «호스트» — 접근 해결자(`jit_link_access`) · 값 채우개(`jlink_vfill`) · 손 조립 몸 ──────
 *
 * ★jit.c 가 jit_link.inc 뒤에서 include 한다.  링커가 모르는 자원 레이아웃(`jit_cpu_t`)은 여기서 준다.
 * ───────────────────────────────────────────────────────────────────────── */


/* ★★`memf` 의 «의도 절반» 은 게이트 절반 «밖» 이어야 한다 — 자원 어휘와 링커의 자르는 자리가 서로 모르는 채
 *   맞아떨어지는 자리라, **단언**한다. */
_Static_assert((JIT_MEMF_RMW & JLINK_MEMF_GATE) == 0,
               "JIT_MEMF_RMW must live outside JLINK_MEMF_GATE - "
               "otherwise the knob gate would demand the RMW intent");
_Static_assert((JIT_MEMF_RES & JLINK_MEMF_GATE) == 0,
               "JIT_MEMF_RES must live outside JLINK_MEMF_GATE - "
               "otherwise the knob gate would demand the residency form");

/* ── 자리 → 변위 «한 벌» — 「그 자리의 색인 하나가 자원의 어디인가」 (자리는 `places.dsl` 이 선언한다) ──
 *
 * ★`GPR<1>` 의 색인 4..7 이 앞 네 «칸» 의 위쪽 바이트다 — 그 접기가 여기 한 곳에만 있다.
 * ★자리를 «안 말한» 구멍(`JED_PLC_NONE`)은 여기 안 온다 (채우개가 거절한다). */
static INT32 jed_slot_disp(const void *ctx, UINT8 plc, UINT8 index)
{
    (void)ctx;
    if (plc == JED_PLC_SEG2)
        return (INT32)((int)offsetof(jit_cpu_t, seg)
                       + (int)index * (int)sizeof(vm_seg_t));
    if (plc == JED_PLC_GPR1 && index >= 4u)
        return (INT32)jit_reg_disp_slot((UINT8)(index - 4u), TRUE);   /* AH·CH·DH·BH */
    return (INT32)jit_reg_disp_slot(index, FALSE);
}

/* ★예산은 코드 캡(`e->overflow`) 하나다 — 넘치면 0 이 위로 올라가고 번역 루프가 명령 시작으로 되감는다. */

/* ── 잔류 플래그 브릿지 — 명령 «안» 의 한 수 ─────────────────────────────────────
 *
 * ★§flags-resident — 명령 경계에서 호스트 EFLAGS = 게스트 산술 플래그다.  명령 «안» 에서 플래그가 파일로 내려가
 *   있으면(`*flags_live` 0 — 그 명령 안의 지역 사실) 여기서 다시 올린다. */
static void jed_fl_bridge(jit_emit_t *e, UINT8 *flags_live)
{
    if (!*flags_live) { je_load_flags(e, JIT_RFLAGS_DISP); *flags_live = 1u; }
}

/* ── x87 상주 브릿지 — 플래그 브릿지의 **거울** ──────────────────────────────
 *
 * 조각이 `fp_req` 로 선언한 요구와 이 블록의 상태가 어긋날 때만 경계 연산을 낸다.
 * ★**플래그 브릿지보다 «먼저» 불린다** — 프롤로그가 RAX/RDI 와 호스트 EFLAGS 를 깬다.  순서를 뒤집으면
 *   «막 올린 플래그» 를 프롤로그가 깬다.
 * ★`k` 를 받는다 — 프롤로그의 바일이 「몇 명령 커밋」인지는 배치의 사실이다.
 * ★`e->fpu_live` 가 NULL 이면 «상주 개념이 없는 판» 이다 — 아무것도 안 낸다. */
static void jed_fp_bridge(jit_emit_t *e, UINT8 *flags_live, UINT8 fp_req, UINT32 k)
{
    /* ★★§x87-chain-entry — x87 은 블록 진입 때 언제나 얹혀 있다 (C→JIT 진입이 올린다).  `*live` = 「이 블록에서
     *   CR0.EM|TS 가드를 냈나」: 첫 RESIDENT 조각 앞에 한 번 (플래그를 안 깬다).  FLUSHED 계약은 없다 — 이미지를
     *   읽는 겹은 스스로 내렸다 올린다 (`fpu.c`).  오면 멈춘다. */
    UINT8 *live = e->fpu_live;
    if (!live) return;
    if (fp_req == JLINK_FP_RESIDENT) {
        if (*live) return;                     /* 이 블록에서 가드를 이미 냈다 */
        jit_emit_fpblock_prologue(e, k, *flags_live, 0u);
        *live = 1u;
    } else if (fp_req == JLINK_FP_FLUSHED) {
        jit_strict_die("§x87-chain-entry", "FLUSHED 계약이 남은 조각 — 이미지를 읽는 겹은 스스로 내렸다 올린다");
    }
}

/* ── ★§c1-simd-guard — MMX/SSE 조각의 브릿지.  블록 가드 (`jit_emit_fpblock_prologue`) 는 x87 규칙 (EM|TS → #NM) 이다 —
 *   SIMD 는 다르다: MMX 는 EM → #UD · SSE 는 EM 또는 ¬OSFXSR → #UD 가 TS 의 #NM 보다 먼저 (Bochs BxNoMMX/BxNoSSE · 실리콘
 *   simdsem).  예전엔 x87 가드가 먼저 서서 EM=1 의 MMX/SSE 가 #NM 을 받았고, 리얼 모드는 VM 으로 샜다.
 *   · 게이트가 있는 조각 (SSE · MMX GPR 폼 · FXSAVE/FXRSTOR — `jit_helper_simd_gate` / `x87_fxsr_img` 가 그 순서로 낸다):
 *     블록 가드를 «안» 낸다 (`*live` 도 안 세운다 — 뒤의 x87 조각이 자기 가드를 낸다).  x87 은 블록 진입 때 이미 얹혀 있어
 *     가드가 싣는 것은 없다.
 *   · 게이트 없는 MMX 폼 (§mmx-nogate): 블록 가드의 MMX 팔 (`jit_fpu_block_mmx` — EM → #UD · TS → #NM).  `*live` 를 세운다:
 *     가드를 지났으면 EM|TS 가 0 이라 뒤의 x87 도 덮인다. */
static void jed_fp_bridge_simd(jit_emit_t *e, UINT8 *flags_live, UINT8 fp_req, UINT32 k, UINT8 mmx_nogate)
{
    UINT8 *live = e->fpu_live;
    if (fp_req != JLINK_FP_RESIDENT) { jed_fp_bridge(e, flags_live, fp_req, k); return; }
    if (!live || !mmx_nogate || *live) return;
    jit_emit_fpblock_prologue(e, k, *flags_live, 1u);
    *live = 1u;
}

/* ── ★§flags-resident — 조각 «안» 두 지점의 잔류를 «효과» 로 접는다: 트랩 자리(`trap_fl`) · 코드 구멍마다(`fl_at`). */
static __attribute__((unused)) int jed_fl_fix(jlink_frag_t *a)
{
    UINT32 k;
    a->trap_fl = a->trap_fl ? JLINK_FLE_LIVE : JLINK_FLE_DEAD;
    for (k = 0; k < a->nchole; k++)
        a->chole[k].fl_at = (UINT8)(a->chole[k].fl_at ? JLINK_FLE_LIVE : JLINK_FLE_DEAD);
    return 1;
}


extern UINT64 g_dsl_res2[2];

/* ★정의는 `jit.c` 뒤쪽이다 (이 파일이 그보다 앞에서 include 된다) — 암묵 선언이면
 * 반환 타입이 `int` 로 접혀 조용히 틀린다. */
static BOOLEAN jit_emit_x87_ptr(jit_emit_t *e,
                                const jea_t *J, UINT32 k, UINT8 *flags_live,
                                UINT8 wflags, const jlink_material_t *m);
/* ── ★GDTR/IDTR 적재 — 손 바이트로 낸다 ──
 *
 * 적재의 «자원» 쪽은 store 셋이다: limit(32) · base(64, 0 확장) · 그리고 «기계» 표식
 *   `g_dtr_dirty = 1`: 런루프 경계가 KVM 으로 GDTR/IDTR 을 되돌리는 표식.
 * 값 규칙(24 비트 마스크·폭)은 부르는 쪽이 이미 적용했다.  호스트 플래그는 이 자리에서 죽어 있다.
 * `lim`·`base` 는 32 비트 값이 든 스크래치(RSI·RDI).  R11 을 주소 임시로 쓴다. */
static __attribute__((unused)) void je_dtr_load(jit_emit_t *e, BOOLEAN is_idt, UINT8 hr_lim, UINT8 hr_base)
{
    int off = is_idt ? (int)offsetof(jit_cpu_t, idtr) : (int)offsetof(jit_cpu_t, gdtr);
    je_store_d(e, hr_lim,  4, JR_BASE, off + (int)offsetof(vm_seg_t, limit));
    je_mov_rr_w(e, 4, hr_base, hr_base);                         /* 0 확장 (base 는 UINT64) */
    je_store_d(e, hr_base, 8, JR_BASE, off + (int)offsetof(vm_seg_t, base));
    je_movabs(e, JR_R11, JSYM_ADDR(DTR_DIRTY, g_dtr_dirty));
    je_u8(e, 0x41); je_u8(e, 0xC6); je_u8(e, 0x03); je_u8(e, 0x01);   /* mov byte [r11], 1 */
}

/* ★폴트 «무장» — `g_jit_fault` 에 **직접 쓴다**.  두 dword 저장: [+0] = active|vec<<8 · [+4] = err.
 * 스크래치는 R11 (이탈 갈래라 지역 값·임시는 죽어 있다).  집은 안 건드린다 — 뒤따르는
 * `je_epilogue` 가 `homes_live` 대로 내린다. */
static void je_raise_fault(jit_emit_t *e, UINT8 vec, INT32 err)
{
    je_movabs(e, JR_R11, JSYM_ADDR(JIT_FAULT, g_jit_fault));
    je_u8(e, 0x41); je_u8(e, 0xC7); je_u8(e, 0x03); je_u32(e, 1u | ((UINT32)vec << 8));   /* mov dword [r11], … */
    je_u8(e, 0x41); je_u8(e, 0xC7); je_u8(e, 0x43); je_u8(e, 0x04); je_u32(e, (UINT32)err); /* mov dword [r11+4], err */
}

/* ★나눗셈 조립 몸 — proc 판(`je_div_res_proc`)이 쓴다. */
static void je_div_res_core(jit_emit_t *e, UINT8 w, BOOLEAN sgn, UINT32 *kat_out)
{
    UINT32 s_zero, s_ovf = 0, s_ovf2 = 0, s_done;
    /* ① */
    je_test_rr(e, 4, JR_RSI, JR_RSI);
    s_zero = je_jcc_fwd(e, 0x4);                               /* jz → #DE (집 그대로) */
    /* ② */
    je_mov_rr64(e, JR_R8, JR_RAX); je_mov_rr64(e, JR_R9, JR_RDX);
    if (w == 4) {
        je_mov_rr64(e, JR_R10, JR_RDX); je_shift_ri(e, 4u, 8, JR_R10, 32);
        je_alu_rr(e, JALU_OR, 8, JR_RAX, JR_R10);              /* rax = EDX:EAX */
    } else if (w == 2) {
        je_movx_rr(e, JR_RAX, JR_RAX, 2, 4, FALSE);            /* movzx eax, ax */
        je_movx_rr(e, JR_R10, JR_RDX, 2, 4, FALSE); je_shift_ri(e, 4u, 4, JR_R10, 16);
        je_alu_rr(e, JALU_OR, 4, JR_RAX, JR_R10);              /* eax = DX:AX */
        if (sgn) { je_u8(e, 0x48); je_u8(e, 0x63); je_u8(e, 0xC0); }   /* movsxd rax, eax */
    } else {
        if (sgn) { je_u8(e, 0x48); je_u8(e, 0x0F); je_u8(e, 0xBF); je_u8(e, 0xC0); }   /* movsx rax, ax */
        else       je_movx_rr(e, JR_RAX, JR_RAX, 2, 4, FALSE); /* movzx eax, ax */
    }
    if (sgn) {
        /* 제수도 부호 확장 (호출자는 0 확장으로 실었다) */
        if (w == 4)      { je_u8(e, 0x48); je_u8(e, 0x63); je_u8(e, 0xF6); }                  /* movsxd rsi, esi */
        else if (w == 2) { je_u8(e, 0x48); je_u8(e, 0x0F); je_u8(e, 0xBF); je_u8(e, 0xF6); } /* movsx rsi, si */
        else             { je_u8(e, 0x48); je_u8(e, 0x0F); je_u8(e, 0xBE); je_u8(e, 0xF6); } /* movsx rsi, sil */
        if (w == 4) {
            /* ③ INT64_MIN / -1 — 호스트 idiv 가 #DE 를 내기 전에 우리가 거른다 */
            je_alu_ri(e, JALU_CMP, 8, JR_RSI, 0xFFFFFFFFu);    /* cmp rsi, -1 */
            { UINT32 s_nm1 = je_jcc_fwd(e, 0x5);               /* jne → 계속 */
              je_movabs(e, JR_R10, 0x8000000000000000ull);
              je_alu_rr(e, JALU_CMP, 8, JR_RAX, JR_R10);
              s_ovf2 = je_jcc_fwd(e, 0x4);                     /* je → #DE (되돌리고) */
              je_patch_fwd(e, s_nm1); }
        }
        je_u8(e, 0x48); je_u8(e, 0x99);                        /* cqo */
    } else {
        je_alu_rr(e, JALU_XOR, 4, JR_RDX, JR_RDX);             /* xor edx, edx */
    }
    /* ④ */
    je_u8(e, 0x48); je_u8(e, 0xF7); je_u8(e, sgn ? 0xFE : 0xF6);   /* div/idiv rsi */
    /* ⑤ 몫 넘침 */
    if (sgn) {
        if (w == 4)      { je_u8(e, 0x4C); je_u8(e, 0x63); je_u8(e, 0xD0); }                  /* movsxd r10, eax */
        else if (w == 2) { je_u8(e, 0x4C); je_u8(e, 0x0F); je_u8(e, 0xBF); je_u8(e, 0xD0); } /* movsx r10, ax */
        else             { je_u8(e, 0x4C); je_u8(e, 0x0F); je_u8(e, 0xBE); je_u8(e, 0xD0); } /* movsx r10, al */
        je_alu_rr(e, JALU_CMP, 8, JR_R10, JR_RAX);
        s_ovf = je_jcc_fwd(e, 0x5);                            /* jne → #DE */
    } else {
        if (w == 4) { je_mov_rr64(e, JR_R10, JR_RAX); je_shift_ri(e, 5u, 8, JR_R10, 32);
                      s_ovf = je_jcc_fwd(e, 0x5); }            /* jnz → #DE */
        else        { je_alu_ri(e, JALU_CMP, 8, JR_RAX, (w == 2) ? 0xFFFFu : 0xFFu);
                      s_ovf = je_jcc_fwd(e, 0x7); }            /* ja → #DE */
    }
    /* ⑥ */
    if (w == 4) {
        je_mov_rr_w(e, 4, JR_RAX, JR_RAX); je_mov_rr_w(e, 4, JR_RDX, JR_RDX);   /* 상위 0 (부호 결과) */
    } else if (w == 2) {
        je_mov_rr_w(e, 2, JR_R8, JR_RAX); je_mov_rr_w(e, 2, JR_R9, JR_RDX);
        je_mov_rr64(e, JR_RAX, JR_R8); je_mov_rr64(e, JR_RDX, JR_R9);
    } else {
        je_movx_rr(e, JR_RAX, JR_RAX, 1, 4, FALSE);            /* movzx eax, al  (q) */
        je_movx_rr(e, JR_RDX, JR_RDX, 1, 4, FALSE);            /* movzx edx, dl  (r) */
        je_shift_ri(e, 4u, 4, JR_RDX, 8);
        je_alu_rr(e, JALU_OR, 4, JR_RAX, JR_RDX);              /* ax = r:q */
        je_mov_rr_w(e, 2, JR_R8, JR_RAX);
        je_mov_rr64(e, JR_RAX, JR_R8); je_mov_rr64(e, JR_RDX, JR_R9);
    }
    /* ⑦ */
    je_load(e, JR_R10, 4, JIT_RFLAGS_DISP);
    je_alu_ri(e, JALU_AND, 4, JR_R10, ~0xC4u);                 /* SF·ZF·PF 지움 */
    je_alu_ri(e, JALU_OR, 4, JR_R10, 0x10u);                   /* AF 세움 */
    je_store(e, JR_R10, 4, JIT_RFLAGS_DISP);
    s_done = je_jmp_fwd(e);
    /* #DE — 되돌리는 갈래 */
    je_patch_fwd(e, s_ovf);
    if (s_ovf2) je_patch_fwd(e, s_ovf2);
    je_mov_rr64(e, JR_RAX, JR_R8); je_mov_rr64(e, JR_RDX, JR_R9);
    je_patch_fwd(e, s_zero);
    je_raise_fault(e, 0u, -1);                                 /* #DE */
    je_epilogue(e, 0u); *kat_out = e->k_at;   /* epilogue 가 집을 내린다 (비트는 폴스루의 것 그대로) · ★꼬리 길이는 집의 생사에 달렸다 */
    je_patch_fwd(e, s_done);
}
/* §bigproc — proc 판의 나눗셈 (지연 굽기 · VMM): #DE 출구 k 는 표지 (JIT_K_RT · §prc-k) */
static int je_div_res_proc(jit_emit_t *e, UINT8 w, BOOLEAN sgn)
{
    UINT32 kat_ = 0;
    je_div_res_core(e, w, sgn, &kat_);
    __builtin_memcpy(e->buf + kat_, &(UINT32){ 0x7FFu }, 4);
    return !e->overflow;
}

/* ── ★§win-frag — 앞 구멍의 창 꼴 (jit.c `jit_win_front`).  구멍이 고른다 (못 내면 비-창) — x87 재료는 레시피가 사본에 gs 를
 *   붙인다.  (읽기·쓰기 재료 접근 헬퍼는 창 꼴을 스스로 정한다.) */
static void jl_win_begin(UINT8 need, UINT8 wfa, UINT8 wfl) { g_win_need = need; g_win_wfa = wfa; g_win_wfl = wfl; g_win_did = FALSE; }
static int jl_win_end(int r)
{
    if (!g_win_cnt_off && r && g_win_need == 2u && g_win_did) g_win_rej[3]++;
    g_win_need = 0u; g_win_wfa = 0u; g_win_wfl = 0u;
    return r;
}
/* 손 접근 (스택 · LEAVE · 문자열) 의 재료와 첫 접근 사실 (`wfa` · `wfl` — 재료 레코드에서).  창 착지는 gs 없는 사본이다.
 *   종류: 0 적재(폭 4 = mov · 좁으면 movzx → 32) · 1 R11 저장 · 2 적재(폭 그대로 mov — 값 규약 RSI 의 좁은 폭). */
static BOOLEAN jl_hand_mat_make(jlink_material_t *m, UINT8 *wa, UINT8 *wl, unsigned kind, UINT8 w, UINT8 hr)
{
    jmat_begin(m);
    if (kind == 1u)                     jmat_mov_m0r(m, w, JR_R11);
    else if (kind == 2u || w == 4u)     jmat_mov_rm0(m, w, hr);
    else                                jmat_movx_rm0(m, hr, w, 4u, FALSE);
    if (!m->len || m->len > JLINK_MAT_MAX) { g_jlink_place_why = "손 재료: 명령을 못 냈다"; return FALSE; }
    *wa = jmat_wfa1(m); *wl = jmat_wfl1(m);
    return TRUE;
}
/* 재료는 (종류 · 폭 · 레지스터) 만으로 정해진다 — 처음 한 번 낸 것을 표에 두고 복사한다 (접근마다 `je_*` 로 다시 조립하지 않는다). */
static BOOLEAN jl_hand_mat(jlink_material_t *m, UINT8 *wa, UINT8 *wl, unsigned kind, UINT8 w, UINT8 hr)
{
    static struct { UINT8 st, wa, wl; jlink_material_t m; } c_[3][9][16];   /* st: 0 아직 · 1 됨 · 2 못 냄 */
    if (kind > 2u || w > 8u || hr > 15u) return jl_hand_mat_make(m, wa, wl, kind, w, hr);
    __typeof__(c_[0][0][0]) *x = &c_[kind][w][hr];
    if (!x->st) x->st = jl_hand_mat_make(&x->m, &x->wa, &x->wl, kind, w, hr) ? 1u : 2u;
    if (x->st != 1u) { g_jlink_place_why = "손 재료: 명령을 못 냈다"; return FALSE; }
    *m = x->m; *wa = x->wa; *wl = x->wl;
    return TRUE;
}

/* ── 스택 접근의 몸 (레시피 3 = 팝 읽기 · 4 = 푸시 쓰기) — proc 굽기 (`jit_proc_stk`) 의 것.  블록 자리는 `jf_stk_acc` (jit_fast.inc).
 *   푸시의 값은 `from_hr`(RSI 로 옮긴다) · 팝의 값은 `hr` 로.  집이 살아 있어야 한다. */
static int jit_emit_stk_acc(jit_emit_t *e, UINT8 recipe, UINT8 w, UINT8 from_hr, UINT8 hr, UINT32 k, UINT8 fl, BOOLEAN term)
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
        const BOOLEAN r11ok = JIT_IS_SS32B0(g_xlate_mode);
        /* §mat-hole — 쓰기 재료 레시피 (재료 `mov [rsi], r11` · 값은 칸에서 되올린다).  창은 R11 이 앞 구멍을 건너는 판만 (wfa 0 = 창 안 감) */
        {   jlink_material_t m_; UINT8 wa_, wl_;
            if (!jl_hand_mat(&m_, &wa_, &wl_, 1u, w, JR_R11)) return 0;
            if (from_hr != JLINK_NO_HR && from_hr != JR_RSI)
                je_mov_rr64(e, JR_RSI, from_hr);
            je_store_d(e, JR_RSI, 8, JR_BASE, JIT_STRWVAL_DISP);          /* 값 — 꼬리를 건넌다 (느린 길의 본문 B 가 되읽는다) */
            if (r11ok) je_mov_rr64(e, JR_R11, JR_RSI);
            if (!jpr_write_mat(e, &J, k, &fl, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), &m_, r11ok ? wa_ : 0u, wl_, term, TRUE))
                { g_jlink_place_why = "jit_link_access:635"; return 0; } }
    } else {
        J.disp = 0;
        {   jlink_material_t m_; UINT8 wa_, wl_;                            /* §mat-hole — 읽기 재료 레시피 (값 ← [rsi]) */
            if (!jl_hand_mat(&m_, &wa_, &wl_, 0u, w, hr)) return 0;
            if (!jpr_read_mat(e, &J, k, &fl, (UINT8)(JIT_MEMF_LOAD | JIT_MEMF_RES), &m_, wa_, wl_))
                { g_jlink_place_why = "jit_link_access:642"; return 0; } }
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
static int jit_link_access_(jit_emit_t *e, jit_acc_ctx_t *c, UINT8 recipe, const jlink_acc_t *a);
static int jit_link_access(jit_emit_t *e, jit_acc_ctx_t *c, UINT8 recipe,
                           const jlink_acc_t *a)
{
#ifdef JIT_SPEEDTEST
    extern UINT64 g_jit_cyc_acc;
    UINT64 _t = tsc_rdtsc(); int _r = jit_link_access_(e, c, recipe, a); g_jit_cyc_acc += tsc_rdtsc() - _t; return _r;
#else
    return jit_link_access_(e, c, recipe, a);
#endif
}
static int jit_link_access_(jit_emit_t *e, jit_acc_ctx_t *c, UINT8 recipe,
                            const jlink_acc_t *a)
{
    UINT8 fl = a->fl_at;
    /* 레시피 2 — SMC 지연 bail. */
    if (recipe == 2u) {
        if (!c->term) {                                  /* §term-smc — 종결자는 안 나간다 (꼬리가 표지를 지운다) */
            if (fl) je_bail_if_selfmod_live(e, c->k, (UINT64)(UINTN)&g_selfmod_hit, JIT_RFLAGS_DISP);   /* 플래그가 산 자리 (calc 조각 끝) */
            else    je_bail_if_selfmod(e, c->k, (UINT64)(UINTN)&g_selfmod_hit);
        }
        { if (e->overflow) g_jlink_place_why = "jit_link_access:585(overflow)"; return e->overflow ? 0 : 1; }
    }
    /* ── 레시피 6 — **§sp-undo 기록**.  「이 명령(k)이 SP 를 «지금 값» 에서 옮긴다」 —
     * 블록 런이 k 에서 bail 하고 돌아오면 디스패처가 SP 를 여기 적힌 값으로 되돌린다
     * (`jit_sp_undo_settle`).  SP 커밋 뒤에 폴트할 걸음이 있는 명령의 **첫 문장 앞**에 한 번 낸다.
     * ★RDI 는 여기서 죽어 있다. */
    if (recipe == 6u) {
        if (!e->homes_live) { g_jlink_place_why = "jit_link_access:593"; return 0; }     /* ESP 의 집(R12)이 살아 있어야 값이 정본이다 */
        je_movabs(e, JR_RDI, (UINT64)(UINTN)&g_jit_sp_undo);
        je_store_imm_d(e, 4u, JR_RDI, (int)__builtin_offsetof(jit_sp_undo_t, k), c->k);
        je_store_d(e, JR_R12, 8, JR_RDI, (int)__builtin_offsetof(jit_sp_undo_t, sp));   /* ESP 집 — 고정 매핑 ESP→R12 */
        je_store_imm_d(e, 1u, JR_RDI, (int)__builtin_offsetof(jit_sp_undo_t, valid), 1u);
        g_xs.spundo = TRUE;                                       /* 번역기가 이 명령 끝에서 지운다 (jit.c §sp-undo) */
        { if (e->overflow) g_jlink_place_why = "jit_link_access:598(overflow)"; return e->overflow ? 0 : 1; }
    }
    /* ── 레시피 7/8 — **«움직이는 자리»**(문자열).  주소가 세그먼트 + 인덱스 레지스터이고,
     * 그 셋(슬롯·주소 크기·세그먼트)은 `strp` 한 바이트가 진다. */
    if (recipe == 7u || recipe == 8u) {
        /* ★«움직이는 자리» 를 **인라인**으로 낸다.  EA 는 그릇 하나로 곧장 선다: 베이스가 인덱스 레지스터(SI/DI)이고
         *   인덱스·변위·스케일이 «없다» — 주소 크기의 접기는 `base_w` 가 진다.
         * ★세그먼트는 구운 상수(`strp`)이거나 마디에서 온다. */
        jea_t J;
        UINT8 strp = a->strp;
        if (a->seg_off != (UINT8)JLINK_OFF_NONE && c->args)
            strp = (UINT8)(strp | (UINT8)((c->args[a->seg_off] & 7u) << 4));
        __builtin_memset(&J, 0, sizeof J);
        J.seg     = JLINK_STR_SEG(strp);
        J.base    = JLINK_STR_SLOT(strp);      /* SI=6 · DI=7 — 게스트 자리 번호 */
        J.index   = 0xFFu;                     /* 없다 */
        J.shift   = 0u;
        J.a32     = JLINK_STR_A32(strp);
        J.w       = a->w;
        J.base_w  = lop_addr_regw(J.a32);
        J.index_w = 0u;
        J.disp    = 0;
        J.add     = 0u;
        /* ★잔류 문자열 접근 (strp 비트 7).  EA base(SI/DI)는 «집» 에 있다 (`jpr_ea_head` 가 고정 매핑으로 읽는다).
         *   읽기: 재료 레시피가 값을 `a->hr`(=RES_VAL)로.  쓰기: 값은 `str_wval` 칸에 있다 — 재료 레시피가 되읽어 `[rsi]` 에 넣는다. */
        if (JLINK_STR_ISRES(strp)) {
            if (recipe == 7u) {
                {   jlink_material_t m_; UINT8 wa_, wl_;                    /* §mat-hole — 읽기 재료 레시피 (값 ← [rsi] → RES_VAL) */
                    if (!jl_hand_mat(&m_, &wa_, &wl_, 2u, J.w, a->hr)) return 0;
                    if (!jpr_read_mat(e, &J, c->k, &fl, (UINT8)(JIT_MEMF_LOAD | JIT_MEMF_RES), &m_, wa_, wl_))
                        { g_jlink_place_why = "jit_link_access:708"; return 0; } }
                { if (e->overflow) g_jlink_place_why = "jit_link_access:710(overflow)"; return e->overflow ? 0 : 1; }
            }
            {   jlink_material_t m_; UINT8 wa_, wl_;                        /* §mat-hole — 쓰기 재료 레시피 (재료 `mov [rsi], r11` · 값은 칸 — 창 없음) */
                if (!jl_hand_mat(&m_, &wa_, &wl_, 1u, J.w, JR_R11)) return 0;
                if (!jpr_write_mat(e, &J, c->k, &fl, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES), &m_, 0u, wl_,
                                   (BOOLEAN)(a->defer || (c->term && (c->term_store = 1u))), TRUE))
                    { g_jlink_place_why = "jit_link_access:713"; return 0; } }
            { if (e->overflow) g_jlink_place_why = "jit_link_access:718(overflow)"; return e->overflow ? 0 : 1; }
        }
        /* 문자열 접근은 전부 잔류다 — RES 비트 없는 접근은 «없어야» 하므로 거절한다 (은밀 오배출 대신). */
        g_jlink_place_why = "jit_link_access: 문자열은 전부 잔류 (RES 없는 접근 거절)";
        return 0;
    }
    g_jlink_place_why = "jit_link_access: proc 굽기가 쓰는 레시피(2 · 6 · 7 · 8)가 아니다";
    return 0;
}

/* ── ★★값 구멍 채우개 — 인수 바이트열에서 ─────────────────────────────────
 *
 * 링커가 넘기는 것은 «레시피 + 재료(마디 오프셋)» 뿐이고, 그 마디의 뜻은 여기서만 안다:
 *     IMM · IDX · SEG → 마디 값 그대로
 *     SLOT            → `jed_slot_disp(자리, 색인)`
 *
 * ★★`plc == JED_PLC_NONE` 인 SLOT 은 **거절**한다 — 자리 없이 `GPR<4>` 로 새면 색인 4..7
 *   (AH·CH·DH·BH)이 ESP·EBP·ESI·EDI 자리로 간다. */
static int jed_pool_vfill(const void *vctx, UINT8 recipe, UINT8 off, UINT8 plc,
                          UINT8 csize, UINT32 *out)
{
    const jit_acc_ctx_t *c = (const jit_acc_ctx_t *)vctx;
    UINT32 v = 0;
    if (!c || !c->args || !csize || csize > 4u) return 0;
    if ((unsigned)off + csize > JLINK_MAX_ARGB) return 0;
    /* 마디를 직접 읽는다 — 어느 마디인지는 구멍이 든다. */
    __builtin_memcpy(&v, c->args + off, csize);
    if (recipe == JLINK_RCP_IMM || recipe == JLINK_RCP_IDX
            || recipe == JLINK_RCP_SEG) { *out = v; return 1; }
    if (recipe != JLINK_RCP_SLOT) return 0;
    if (plc == JED_PLC_NONE) return 0;         /* ★거절 — 위 주석 */
    *out = (UINT32)jed_slot_disp((const void *)0, plc, (UINT8)v);
    return 1;
}

/* ── ★★고정 매핑 (DESIGN-RESIDENCY §0) — REG 구멍의 재료 → 슬롯 변위 · 집 · 필드 답 ────
 *
 *   EAX→RAX  ECX→RCX  EDX→RDX  EBX→RBX  ESP→R12  EBP→R13  ESI→R14  EDI→R15
 *
 * 인수 바이트열의 마디(색인) + 자리(plc).  «집» 은 그 슬롯이 사는 32 비트 호스트 레지스터
 * (브릿지의 적재/되쓰기 자리).  «답» 은 구멍에 패치할 번호: w=1 이면 게스트 바이트 색인
 * 그대로(0~7 = AL CL DL BL AH CH DH BH — 호스트와 동일 인코딩), w≥2 면 집과 같다.
 * ★상위 바이트(색인 4..7)의 집은 슬롯 색인-4 의 것이다 (AH 의 집은 RAX). */
/* (표는 `jit_regdisp.inc` 의 `g_jit_reg_home` 한 벌 — 잔류 EA 머리와 나눠 쓴다.) */
#define g_jed_reg_home g_jit_reg_home

/* ── ★★값 채우개 «한 벌» — 링커가 이름으로 부른다.  REG 구멍은 고정 매핑의 «필드 답», 나머지는 `jed_pool_vfill`. */
static int jlink_vfill(const jit_acc_ctx_t *c, UINT8 recipe, UINT8 off, UINT8 plc,
                       UINT8 csize, UINT32 *out)
{
    if (recipe == JLINK_RCP_REG) {   /* 고정 매핑의 «필드 답» 만 (변위·집은 놓기가 안 쓴다) */
        UINT8 idx;
        if (off >= JLINK_OFF_FIXED0 && off < JLINK_OFF_FIXED0 + 8u) idx = (UINT8)(off - JLINK_OFF_FIXED0);
        else {
            if (!c || !c->args || off >= JLINK_MAX_ARGB) return 0;
            idx = c->args[off];
        }
        if ((plc != JED_PLC_GPR1 && plc != JED_PLC_GPR2 && plc != JED_PLC_GPR4) || idx >= 8u) return 0;
        *out = (plc == JED_PLC_GPR1) ? idx : g_jit_reg_home[(plc == JED_PLC_GPR1 && idx >= 4u) ? idx - 4u : idx];
        return 1;
    }
    return jed_pool_vfill(c, recipe, off, plc, csize, out);
}
