/* ── 자원 «변위» 와 잔류 flush (jit.c 가 include 한다) ────────
 *
 * 방출된 바이트에 이 변위가 그대로 굳는다 — 방출기(jit_fast · proc 생성물)가 모두 이 한 벌을 본다.
 * ───────────────────────────────────────────────────────────────────────── */

/* 슬롯 «번호» 하나에서 나오는 변위. */
static INT8 jit_reg_disp_slot(UINT8 slot, BOOLEAN high8)
{
    int off = (int)offsetof(jit_cpu_t, gpr) + (int)slot * 8 + (high8 ? 1 : 0);
    return (INT8)off;   /* 범위는 아래 `_Static_assert` 가 지킨다 */
}

/* ★★고정 매핑 (docs/cpu/dsl/DESIGN-RESIDENCY.md §0) — 게스트 슬롯(x86 번호순) → 그 «집» 호스트 레지스터.
 *   EAX→RAX  ECX→RCX  EDX→RDX  EBX→RBX  ESP→R12  EBP→R13  ESI→R14  EDI→R15
 * 브릿지(`jed_pool_regmap`)·잔류 EA 머리(`jit_emit_res_ea_head`)·proc 생성물(`JIT_HOME_n`)이 같은 표를 본다 —
 * 두 벌이면 한쪽이 어긋나도 빌드가 통과한다. */
#define JIT_HOME_0 0u    /* EAX → RAX */
#define JIT_HOME_1 1u    /* ECX → RCX */
#define JIT_HOME_2 2u    /* EDX → RDX */
#define JIT_HOME_3 3u    /* EBX → RBX */
#define JIT_HOME_4 12u   /* ESP → R12 */
#define JIT_HOME_5 13u   /* EBP → R13 */
#define JIT_HOME_6 14u   /* ESI → R14 */
#define JIT_HOME_7 15u   /* EDI → R15 */
static const UINT8 g_jit_reg_home[8] = { JIT_HOME_0, JIT_HOME_1, JIT_HOME_2, JIT_HOME_3,
                                         JIT_HOME_4, JIT_HOME_5, JIT_HOME_6, JIT_HOME_7 };

/* ── ★★집 여덟의 «적재» 와 «내리기» (DESIGN-RESIDENCY §12) ─────────────────
 * 겹 호출 자리·블록 경계·이탈이 이 둘로 수렴한다.  적재는 32 비트(상위 0), 내리기는
 * 64 비트 저장 한 명령 — 집의 상위 32 비트는 언제나 0 이므로(적재가 0 확장, 쓰기는 ≤32
 * 비트 폼) `je_store(…,4)` 의 «저장 + 상위 0» 두 명령과 같은 결과다.
 * ★`homes_live` 비트를 같이 옮긴다 — 바이트와 상태가 갈리는 «둘째 사본» 을 안 둔다. */
/* ★`jit_emit.h` 의 이탈 flush(`je_exit_flush_homes`)는 집 표를 못 보므로 «변위 = 8·슬롯» 을
 *   상수로 굽는다 — 그 전제를 여기서 단언한다 (깨지면 빌드가 멈춘다, 조용히 어긋나지 않는다). */
_Static_assert((int)offsetof(jit_cpu_t, gpr) == 0, "gpr[] must be first - je_exit_flush_homes bakes disp = 8*slot");
_Static_assert(sizeof(((jit_cpu_t *)0)->gpr[0]) == 8, "gpr slot must be 8 bytes - je_exit_flush_homes bakes disp = 8*slot");
static inline void je_load_homes(jit_emit_t *e)
{
    unsigned s;
    for (s = 0; s < 8u; s++) je_load(e, g_jit_reg_home[s], 4u, jit_reg_disp_slot((UINT8)s, FALSE));
    e->homes_live = 1u;
}
static inline void je_flush_homes(jit_emit_t *e)
{
    unsigned s;
    for (s = 0; s < 8u; s++) je_store_d(e, g_jit_reg_home[s], 8u, JR_BASE, (int)jit_reg_disp_slot((UINT8)s, FALSE));
    e->homes_live = 0u;
}

/* ★★`INT8` 변위는 **±127 안의 필드에만** 쓸 수 있다.  넘으면 컴파일러가 말없이
 *   감아서 «다른 필드»를 가리키는 바이트가 나간다 — 경고도, 게이트의 불일치도
 *   없다(두 경로가 같은 매크로를 쓰므로 바이트 대조는 통과한다).
 *   실측 2026-09-01: `JIT_SHADOW_DISP` 가 273 → 17 로 감겨, STI 가
 *   `int_shadow` 대신 **게스트 DH** 에 2 를 썼다.  리얼모드 부팅이 COMMAND.COM
 *   적재에서 죽었고, 원인을 찾는 데 이 세션의 절반이 들었다.
 *   ∴ 범위를 **단언한다** — 벗어나면 빌드가 멈춘다. */
#define JIT_DISP8_OK(f) \
    _Static_assert((int)offsetof(jit_cpu_t, f) <= 127, \
                   "field is outside the INT8 displacement range - "\
                   "use the _OFF (disp32) form: " #f)
#define JIT_RFLAGS_DISP ((INT8)offsetof(jit_cpu_t, rflags))
#define JIT_RIP_DISP    ((INT8)offsetof(jit_cpu_t, rip))
JIT_DISP8_OK(rflags);
JIT_DISP8_OK(rip);
/* ★`gpr[]` 은 구조체 «맨 앞» 이라 disp8 안에 든다 — 그 사실도 단언해 둔다
 *   (레이아웃이 바뀌면 `jit_reg_disp` 가 통째로 조용히 틀린다). */
_Static_assert((int)offsetof(jit_cpu_t, gpr) + 7 * 8 + 1 <= 127,
               "gpr[] moved outside the INT8 displacement range - "
               "jit_reg_disp must go disp32");
/* ★★여기부터는 **disp8 밖**이다 (실측: cr0=240 · cr3=248 · cr4=256 · cr2=264 ·
 *   cpl=272 · int_shadow=273).  그래서 `INT8` 이 아니라 **`int` 오프셋**으로 두고,
 *   내는 쪽이 `je_load_d`/`je_store_d`/`je_store_imm_d`(자동 disp8/disp32)를 쓴다. */
/* ★`rflags` 는 disp8 안이지만 «모드 조회» 는 세 필드를 한 규칙으로 읽으므로
 *   `_OFF` 판도 둔다 — 자리마다 형이 갈리면 그게 다음 실수의 씨앗이다. */
#define JIT_RFLAGS_OFF  ((int)offsetof(jit_cpu_t, rflags))
#define JIT_CPL_OFF     ((int)offsetof(jit_cpu_t, cpl))
#define JIT_CR0_OFF     ((int)offsetof(jit_cpu_t, cr0))
/* ★세그먼트 구간 `segfb[s][4]` — 세그먼트 적재가 `seg` 와 함께 쓴다. */
#define JIT_SEGFB_OFF   ((int)offsetof(jit_cpu_t, segfb))
#define JIT_SEGFB_SZ    32
_Static_assert(JIT_SEGFB_SZ == (int)sizeof(((jit_cpu_t *)0)->segfb[0]), "segfb: 한 칸");
#define JIT_CR4_OFF     ((int)offsetof(jit_cpu_t, cr4))
#define JIT_EFL_ID_OFF  ((int)offsetof(jit_cpu_t, efl_id))   /* §cpu-part — DSL idbit() */
/* ★번역 코드가 «읽는» 숨은 레지스터들 (MOV r32,CRn · SGDT/SIDT).  같은 `_OFF`
 * 규칙: `je_load_d` 로 읽고, 폭은 프리미티브 표(`embackend.py`)가 든다. */
#define JIT_CR2_OFF     ((int)offsetof(jit_cpu_t, cr2))
#define JIT_CR3_OFF     ((int)offsetof(jit_cpu_t, cr3))
#define JIT_GDTR_BASE_OFF   ((int)(offsetof(jit_cpu_t, gdtr) + offsetof(vm_seg_t, base)))
#define JIT_GDTR_LIMIT_OFF  ((int)(offsetof(jit_cpu_t, gdtr) + offsetof(vm_seg_t, limit)))
#define JIT_IDTR_BASE_OFF   ((int)(offsetof(jit_cpu_t, idtr) + offsetof(vm_seg_t, base)))
#define JIT_LDTR_SEL_OFF    ((int)(offsetof(jit_cpu_t, ldtr) + offsetof(vm_seg_t, selector)))   /* SLDT */
#define JIT_TR_SEL_OFF      ((int)(offsetof(jit_cpu_t, tr)   + offsetof(vm_seg_t, selector)))   /* STR  */
#define JIT_IDTR_LIMIT_OFF  ((int)(offsetof(jit_cpu_t, idtr) + offsetof(vm_seg_t, limit)))
/* STI 의 인터럽트 그림자 — 「이 명령 + 다음 명령 동안 IRQ 를 막는다」. */
#define JIT_SHADOW_OFF  ((int)offsetof(jit_cpu_t, int_shadow))
#define JIT_BUDGET_OFF  ((int)offsetof(jit_cpu_t, budget_left))   /* §budget-bridge */

static void jit_flush_flags(jit_emit_t *e, UINT8 *flags_live)
{
    if (*flags_live) { je_flags_merge(e, JIT_RFLAGS_DISP); *flags_live = 0; }
}

/* ★§flags-resident — 방출 함수 본문의 «출구 팔» (raise · unmodeled).  문 괄호 안이면 이미지에서 게스트
 *   플래그를 되올리고 스택을 풀며(`je_eflags_restore_sahf`), 게스트 플래그를 파일에 앉힌 뒤 나간다.
 *   ★언제나 앉힌다 — 진입에서 게스트 플래그를 호스트에 올리라고 요구한다(RD_ALL).
 *   ★폴스루 쪽 상태는 그대로다 — 잔류 비트는 안 건드리고, 괄호 깊이는 `je_exit_arm_end` 가 되돌린다.
 *   반환값 = 괄호를 풀었나 (`je_exit_arm_end` 에 넘긴다).  괄호는 한 겹뿐이다 (겹치지 않게 낸다). */
static __attribute__((unused)) UINT8 je_exit_arm_begin(jit_emit_t *e)
{
    UINT8 hs = (UINT8)(e->host_stack != 0u);
    if (hs) je_eflags_restore_sahf(e);
    je_flags_merge(e, JIT_RFLAGS_DISP);
    return hs;
}
static __attribute__((unused)) void je_exit_arm_end(jit_emit_t *e, UINT8 hs)
{
    if (hs) e->host_stack = (UINT8)(e->host_stack + 16u);
}

/* Emit the LEA effective-address computation of memory operand L into RAX:
 *   RAX = (base + index*scale + disp) & addrmask     (NO segment base added)
 * This is jit_emit_fast_ea's address arithmetic minus the seg-base add and the
 * TLB checks — LEA never dereferences, so there is no fault/MMIO path.  The host
 * ALU ops clobber host flags, so callers flush live flags first.  Uses RAX (the
 * accumulator/result) and RCX (the index temp).  The store width (operand size,
 * which may differ from address size) is applied by the caller's je_store. */
/* LEA 의 EA 산술 — 재료는 `offset` 그릇의 필드뿐이다 (세그먼트도 접근 폭도 안 쓰고,
 * 역참조가 없으니 memargs 슬롯도 없다).  `shift` 는 곱수가 아니라 **로그**다 — 그릇이
 * 그렇게 싣는다. */
static void jit_emit_lea_ea_f(jit_emit_t *e, UINT8 base_slot, UINT8 base_w,
                              UINT8 index_slot, UINT8 index_w, UINT8 shift,
                              INT32 disp, UINT8 addr32)
{
    /* ★§flags-resident — 플래그 중립 (`mov`·`movzx`·`lea` 만). */
    int gpr0 = (int)offsetof(jit_cpu_t, gpr);
    if (base_slot != 0xFFu) {
        je_load(e, JR_RAX, 4, (INT8)(gpr0 + (int)base_slot * 8));
        if (base_w == 2) je_movx_rr(e, JR_RAX, JR_RAX, 2u, 4u, FALSE);                        /* movzx eax, ax */
    } else {
        je_mov_imm(e, JR_RAX, 0);
    }
    if (index_slot != 0xFFu) {
        je_load(e, JR_RCX, 4, (INT8)(gpr0 + (int)index_slot * 8));
        if (index_w == 2) je_movx_rr(e, JR_RCX, JR_RCX, 2u, 4u, FALSE);                      /* movzx ecx, cx */
        je_rex_x(e, 4u, JR_RAX, JR_RCX, JR_RAX); je_u8(e, 0x8D);
        je_mem(e, JR_RAX, JR_RAX, JR_RCX, shift, 0, 0);                                       /* lea eax, [rax + rcx<<shift] */
    }
    if ((UINT32)disp != 0) {
        je_rex_x(e, 4u, JR_RAX, JR_NONE, JR_RAX); je_u8(e, 0x8D);
        je_mem(e, JR_RAX, JR_RAX, JR_NONE, 0u, disp, 0);                                      /* lea eax, [rax + disp] */
    }
    if (!addr32) je_movx_rr(e, JR_RAX, JR_RAX, 2u, 4u, FALSE);                                /* movzx eax, ax */
}

/* ── ★SP 산술 (SS.D 접기) — calc proc 이 «자기 바이트로» 낸다 ──────────────────────
 *
 * `sp += hr` / `sp = hr` 인데 폭이 **SS.D** 다 (런타임 사실, 블록 키에 없다): D=1 이면 ESP
 * 전체, D=0 이면 SP 16 비트만 (상위 보존).  스택 접근 구멍(`jit_link_access` kind 3/4)의 SP
 * 커밋과 **같은 갈래**다.
 * ★집이 살아 있어야 한다 — ESP 의 집은 R12 (고정 매핑).  `hr` 은 값(0 확장).
 * ★★플래그 브래킷이 **없다** — 이 둘은 calc 레인의 문 자리에서만 불리고, calc 레인은 머리에서
 *   호스트 플래그를 내렸으며(`jit_flush_flags`) 플래그를 내는 프리미티브는 제자리에서 커밋한다.
 *   ∴ 문 사이에서 호스트 플래그는 언제나 죽어 있다. */
static __attribute__((unused)) void je_sp_add_r(jit_emit_t *e, UINT8 hr)
{
    je_u8(e, 0x66); je_u8(e, 0xF7); je_modrm_d(e, 0, JR_BASE,
        (int)offsetof(jit_cpu_t, seg) + (int)VM_SEG_SS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, attrib));
    je_u16(e, (UINT16)VM_SEG_ATTR_DB);                       /* test word [ss.attrib], DB */
    {   UINT32 s16 = je_jcc_fwd(e, 0x4);                      /* je → 16 비트 스택 */
        je_alu_rr(e, JALU_ADD, 4u, JR_R12, hr);               /* esp += hr (32) — ESP 집 */
        { UINT32 sdone = je_jmp_fwd(e);
          je_patch_fwd(e, s16);
          je_alu_rr(e, JALU_ADD, 2u, JR_R12, hr);             /* sp += hr (16 — 상위 보존) */
          je_patch_fwd(e, sdone); } }
}

/* ★§opproc — 셸이 proc 판을 부르는 자리: `call rel32` 의 rel32 에 proc 표 첨자를 두고 부르는 쪽이 `JLINK_TC_PROC_CALL` 로 적는다.
 *   플래그 계약 — proc 판은 산 플래그로 들어와 산 플래그로 나간다 (dslc 가 이 호출을 중립 줄로 본다). */
static __attribute__((unused)) void je_call_opproc(jit_emit_t *e, UINT32 ix)
{
    je_u8(e, 0xE8); je_u32(e, ix);
}

/* ★§spstub — 위 접기의 스텁 판 자리: `call rel32` 의 rel32 에 proc 표 첨자(`JIT_OPPROC_SPADD`/`SPSET`)를 두고 부르는 쪽이
 *   `JLINK_TC_PROC_CALL` 로 적는다 (놓기가 재배치).  스텁은 RSI(값)만 깨고 플래그를 안 건드린다 — 셸 판(`*_s`)만 쓴다. */
static __attribute__((unused)) void je_call_spstub(jit_emit_t *e, UINT32 ix)
{
    je_u8(e, 0xE8); je_u32(e, ix);
}

/* `sp = hr` — 같은 접기: D=1 이면 ESP 전체, D=0 이면 SP 16 비트만 (상위 보존).  LEAVE 의
 * `(E)SP ← (E)BP + w` 가 이것이다 (덧셈은 값 쪽에서 하고 여기서 접는다 — 접은 뒤 더한 것과 같다). */
static __attribute__((unused)) void je_sp_set_r(jit_emit_t *e, UINT8 hr)
{
    je_u8(e, 0x66); je_u8(e, 0xF7); je_modrm_d(e, 0, JR_BASE,
        (int)offsetof(jit_cpu_t, seg) + (int)VM_SEG_SS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, attrib));
    je_u16(e, (UINT16)VM_SEG_ATTR_DB);                       /* test word [ss.attrib], DB */
    {   UINT32 s16 = je_jcc_fwd(e, 0x4);                      /* je → 16 비트 스택 */
        je_mov_rr_w(e, 4, JR_R12, hr);                        /* esp = hr (32) — ESP 집 */
        { UINT32 sdone = je_jmp_fwd(e);
          je_patch_fwd(e, s16);
          je_mov_rr_w(e, 2, JR_R12, hr);                      /* sp = hr (16 — 상위 보존) */
          je_patch_fwd(e, sdone); } }
}

/* ★★조건 종결자는 «진짜 분기» 다: `jcc rel32` 하나.  두 rip 은 여기서 안 쓴다 — 번역 꼬리(§2-c 둘째
 *   자리)가 팔마다 `mov dword [rip], imm32` 로 쓰고, taken 팔의 위치를 이 rel32 에 채운다 (`JLINK_TC_BRANCH_SITE`).
 *   그래서 분기 한 자리는 «jcc 1 + 팔의 mov 1» 이다 (cmov + rip 저장 없이).  플래그를 안 건드린다. */
static __attribute__((unused)) void je_emit_jcc_site(jit_emit_t *e, UINT8 cc, UINT32 *at_rel)
{
    je_u8(e, 0x0F); je_u8(e, (UINT8)(0x80u | (cc & 0xFu))); je_u32(e, 0u);
    if (at_rel) *at_rel = e->len - 4u;
}

/* ★§flags-resident — 조건 종결자의 «taken» 자리를 `jmp rel32` 로 (플래그를 안 읽는다).  `jrcxz` 로 먼저 가른 뒤
 *   taken 팔만 여기로 온다 (`jcc` 자리와 같게 꼬리가 이 rel32 를 채운다 — `JLINK_TC_BRANCH_SITE`). */
static __attribute__((unused)) void je_emit_jmp_site(jit_emit_t *e, UINT32 *at_rel)
{
    je_u8(e, 0xE9); je_u32(e, 0u);
    if (at_rel) *at_rel = e->len - 4u;
}
/* `jmp rel8` 전방 — `je_patch_fwd8` 로 메운다. */
static __attribute__((unused)) UINT32 je_jmp8_fwd(jit_emit_t *e)
{ je_u8(e, 0xEB); UINT32 site = e->len; je_u8(e, 0); return site; }
