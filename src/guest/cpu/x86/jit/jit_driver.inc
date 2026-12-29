/* ══ §abs32 (DESIGN-CHAIN §8): 낸 코드가 `[abs32]` 로 짚을 것들의 «닿음» ═════════════════════
 *
 * 드라이버(초인종 `cmp dword [g_jit_exit],0` · 조회의 블록 표·스탬프 배열 · publish)와 직접 엣지가
 * 전역·표를 **SIB 절대 변위**(`… 04 25 disp32`)로 짚는다 — `movabs` 없이 한 명령.  그러려면 셋이 부호 있는
 * 32 비트 안에 있어야 한다: 빌드가 **non-PIE**(vmm.mk `-no-pie` — .data/.bss 가 2 GB 아래)이고 표 둘이
 * `MAP_32BIT` 로 왔다.  여기서 «이름 붙여» 확인한다 — 드라이버 축은 이 값이 참일 때만 열린다.
 * ★스냅샷·툴 영향 없음: 호스트 주소는 어디에도 저장되지 않는다. */
BOOLEAN g_jit_abs32_ok;
static void jit_abs32_check(void)
{
    struct { const char *name; UINT64 a; } t[] = {
        { "g_jit_exit",    (UINT64)(UINTN)&g_jit_exit },
        { "g_selfmod_hit",    (UINT64)(UINTN)&g_selfmod_hit },
        { "g_jit_bad_entry",  (UINT64)(UINTN)&g_jit_bad_entry },
        { "g_dc_gen",         (UINT64)(UINTN)&g_dc_gen },
        { "g_jit_cache",      (UINT64)(UINTN)g_jit_cache + (UINT64)g_jit_cache_n * sizeof(jit_block_t) },
        { "g_jit_step_cache", (UINT64)(UINTN)g_jit_step_cache + sizeof g_jit_step_cache },
        { "g_dc_maxline",     (UINT64)(UINTN)&g_dc_maxline },
        { "g_cpw_pexec",      (UINT64)(UINTN)g_cpw_pexec + sizeof g_cpw_pexec },   /* §page-exec */
        { "g_tlb_base",       (UINT64)(UINTN)&g_tlb_base + sizeof g_tlb_base },   /* §tlb-ctx — 번역 코드가 읽는 칸 */
        { "g_a20_mask",       (UINT64)(UINTN)&g_a20_mask },
        { "g_jit_cache_mask", (UINT64)(UINTN)&g_jit_cache_mask },
        { "g_jit_set_mask",   (UINT64)(UINTN)&g_jit_set_mask },
        { "g_jit_side_exit",  (UINT64)(UINTN)&g_jit_side_exit },
        { "g_jit_fault",      (UINT64)(UINTN)&g_jit_fault },
        { "g_jit_sp_undo",    (UINT64)(UINTN)&g_jit_sp_undo },
        { "guest_pages",      (UINT64)(UINTN)&guest_pages },
        { "g_guest_num_pages",(UINT64)(UINTN)&g_guest_num_pages },
        { "g_jit_lq_pend",    (UINT64)(UINTN)&g_jit_lq_pend },   /* §link-now */
        { "g_win_gs",         (UINT64)(UINTN)g_win_gs + sizeof g_win_gs },   /* §ring0 B2 */
        { "g_jit_glchk",      (UINT64)(UINTN)&g_jit_glchk + 8u },           /* §gl */
        { "g_jit_glchk_ras",  (UINT64)(UINTN)&g_jit_glchk_ras + 8u },       /* §ras */
        { "g_ras",            (UINT64)(UINTN)g_ras + sizeof g_ras },
        { "g_ras_top",        (UINT64)(UINTN)&g_ras_top },
        { "g_gl_fills",       (UINT64)(UINTN)&g_gl_fills + 8u },
        { "g_gl_dummy",       (UINT64)(UINTN)&g_gl_dummy_blk + sizeof(jit_block_t) },
        { "g_win_gs_cur",     (UINT64)(UINTN)&g_win_gs_cur },
    };
    unsigned i; BOOLEAN ok = TRUE;
    for (i = 0; i < sizeof t / sizeof t[0]; i++)
        if (t[i].a >= 0x80000000ull) {
            serial_printf("[jit] ★§abs32: %s 가 2 GB 위다 (%lx) — 낸 코드가 abs32 로 못 짚는다 (PIE 빌드? MAP_32BIT 실패?)\n",
                          t[i].name, (unsigned long)t[i].a);
            ok = FALSE;
        }
    g_jit_abs32_ok = ok;
    if (ok) JLOGF("[jit] §abs32: 전역·블록 표·스텝 표·스탬프 배열 전부 2 GB 아래 (abs32 주소 사용)\n");
}

/* ══ ★★네이티브 드라이버 (docs/cpu/dsl/DESIGN-CHAIN.md §0 · §7) ═══════════════════════
 *
 * C 홉(`jit_run_block` → `jit_run_one`)은 블록이 끝날 때마다 집 여덟을 내리고 `ret`, C 가 CS-limit · 페치
 * xlate · 해시 조회 · 비교 넷 · 스탬프 · 전역 셋 · RF · 간접 `call` 을 돌고, 다음 블록이 집 여덟을 다시
 * 올린다 — 평균 블록이 게스트 3~5 명령이라 그 왕복이 곧 핫패스다 (홉 30~90 cyc, 시간의 10~25 %, 스핀
 * 루프에선 60 %).
 *
 * 이 루틴이 그 홉을 «아레나 밖 RWX 페이지의 asm 한 벌» 로 대신한다.  블록은 프레임 없는 서브루틴(`jit_emit.h`
 * §block-abi)이고, 드라이버가 집 여덟을 «한 번» 올려 체인이 도는 동안 레지스터에 살려 두며 C 로 나갈 때만
 * 내린다 (균일 잔류 — DESIGN-RESIDENCY §2).  홉에서 하는 일은 C 홉이 하던 것을 **그대로** asm 으로 옮긴 것이다 (아래 표);
 * 하나라도 C 가 해야 하는 경우(미스·재번역·폴트·모드 재계산·예산…)는 **OUT** 으로 C 에 돌려주고 C 가 C 홉처럼
 * 한다 — 드라이버는 «히트만 인라인» 이라 새 의미론이 없다.  `JIT_LINK=0` 이면 안 쓴다(C 홉 그대로 = 대조군).
 *
 *   C 홉 (`jit_run_one`)                        드라이버 홉
 *   ─────────────────────────────────────────  ────────────────────────────────────────────────────────
 *   done == ninsn? (bail/side-exit/RIPSET)      `cmp edi, ninsn` (종류 비트가 서면 자동으로 다르다) → OUT
 *   ends_branch ∧ ¬no_chain                     바이트 둘 → OUT
 *   b->mode_dirty / c->jit_mode_dirty           바이트 둘 → OUT (C 가 `jit_mode_refresh`)
 *   int_shadow ∧ ¬b->shadow_entry                히트 뒤 바이트 둘 → OUT (C 가 그림자 판으로 다시 번역) — §shadow-hop
 *   TF                                          → OUT (단일 스텝은 C 의 것)
 *   g_jit_exit (초인종)                      `cmp dword [abs32], 0` → OUT
 *   RF 지우기                                   `and byte [rbp+rflags+2], 0xFE`
 *   g_jit_fault.active·g_jit_side_exit·        네 저장 — 홉 사이에도 «앞 블록의 것» 이 남지 않게
 *     g_selfmod_hit·g_jit_sp_undo.valid = 0     (sp_undo: 앞 블록이 무장한 되돌림 기록이 뒤 블록의 bail 과 맞물리면 안 된다)
 *   CS-limit (#GP 는 C)                          `cmp dc_off, cs.limit ; ja OUT`
 *   페치 xlate (PG=1: TLB 히트만, 미스·#PF·      TLB 항목 valid·tag·accessed·hostpg≠0 (4M 조각 포함) (= `tlb_ad_fresh` 가 부작용
 *     장치 프레임은 C)                             없이 TRUE 인 조건) → frame|off ; 아니면 OUT.  PG=0: identity
 *   A20                                         `and edi, [g_a20_mask]`
 *   해시·비교(valid·gen·tag·mode·rip)           같은 식 (`jit_block_t` 변위는 offsetof 로 유도)
 *   걸친 블록(straddle)                         → OUT (꼬리 페이지의 매핑 확인은 C — jit.c §straddle-tail)
 *   스탬프 (nlines 줄, 범위 밖·불일치는 C)       줄 루프 — 하나라도 다르면 OUT (§exact-inval 의 «살리기» 는 C 의 것)
 *   publish (`cur`)                             `mov [rbp+JIT_CUR_DISP], b`
 *   (홉 계수는 없다 — §xcount 브릿지가 노브 아래에서 정확히 센다)
 *
 * ★스크래치는 RSI·RDI·R8~R11 뿐이다 — RAX·RCX·RDX·RBX·R12~R15 는 집(게스트 GPR)이라 «절대» 안 건드린다.
 * ★플래그는 홉에서 죽어 있다(블록 출구가 파일로 병합했다) → `cmp` 를 마음껏 쓴다.  ★§flags-resident: 블록을 부르기 직전
 *   (`loop_at`)에 다시 올린다 — 블록 진입 계약은 «호스트 EFLAGS = 게스트» 다 (docs/cpu/DESIGN-FLAGS-RESIDENT.md).
 * ★RSP: 드라이버 진입 ≡ 8 → push 6 → ≡ 8 → `call` 로 블록 진입 ≡ 0 (스텁의 `sub rsp,8` 이 겹 호출을 정렬한다).
 * ★전역·표는 전부 `[abs32]` 로 짚는다 — §abs32 (`jit_abs32_check` 가 부팅에 확인하고, 아니면 이 축을 안 연다).
 * ★인코더: 이 파일의 레지스터는 R8~R11 이 많다 — REX 를 «안 내는» 인코더(`je_mov_rr32`·`je_add_rr64`·`je_shr_imm`)
 *   는 쓰지 않는다 ([[project_jit_encoder_silently_folds_r8]]).  REX 가 필요한 것은 아래 `jd_*` 가 직접 낸다. */

/* ── abs32 인코더 (SIB 절대 변위: modrm rm=100 · SIB base=101 index=100) ─────────────────────────────── */
static void jd_abs32_modrm(jit_emit_t *e, UINT8 reg, UINT64 addr)
{ je_u8(e, (UINT8)(((reg & 7u) << 3) | 0x04u)); je_u8(e, 0x25); je_u32(e, (UINT32)addr); }
static void jd_mov_r32_abs(jit_emit_t *e, UINT8 hr, UINT64 addr)          /* mov r32, [abs32] */
{ if (hr & 8u) je_u8(e, 0x44); je_u8(e, 0x8B); jd_abs32_modrm(e, hr, addr); }
static void jd_add_r64_abs(jit_emit_t *e, UINT8 hr, UINT64 addr)          /* add r64, [abs32] (플래그를 쓴다) */
{ je_u8(e, (UINT8)(0x48u | (((hr >> 3) & 1u) << 2))); je_u8(e, 0x03); jd_abs32_modrm(e, hr, addr); }
static void jd_mov_r64_abs(jit_emit_t *e, UINT8 hr, UINT64 addr)          /* mov r64, [abs32] */
{ je_u8(e, (UINT8)(0x48u | (((hr >> 3) & 1u) << 2))); je_u8(e, 0x8B); jd_abs32_modrm(e, hr, addr); }
static void jd_mov_abs_r64(jit_emit_t *e, UINT64 addr, UINT8 hr)          /* mov [abs32], r64 */
{ je_u8(e, (UINT8)(0x48u | (((hr >> 3) & 1u) << 2))); je_u8(e, 0x89); jd_abs32_modrm(e, hr, addr); }
static void jd_and_r32_abs(jit_emit_t *e, UINT8 hr, UINT64 addr)          /* and r32, [abs32] */
{ if (hr & 8u) je_u8(e, 0x44); je_u8(e, 0x23); jd_abs32_modrm(e, hr, addr); }
static void jd_cmp_abs_i8(jit_emit_t *e, UINT64 addr, UINT8 imm)          /* cmp dword [abs32], imm8 */
{ je_u8(e, 0x83); jd_abs32_modrm(e, 7, addr); je_u8(e, imm); }
static void jd_mov_abs8_i(jit_emit_t *e, UINT64 addr, UINT8 imm)          /* mov byte [abs32], imm8 */
{ je_u8(e, 0xC6); jd_abs32_modrm(e, 0, addr); je_u8(e, imm); }
static void jd_mov_abs32_i(jit_emit_t *e, UINT64 addr, UINT32 imm)        /* mov dword [abs32], imm32 */
{ je_u8(e, 0xC7); jd_abs32_modrm(e, 0, addr); je_u32(e, imm); }
/* lea r64, [idx*1 + abs32] — 표의 원소 주소 (base 없음, SIB index) */
static void jd_lea_idx_abs(jit_emit_t *e, UINT8 hr, UINT8 idx, UINT64 addr)
{ je_u8(e, (UINT8)(0x48u | (((hr >> 3) & 1u) << 2) | (((idx >> 3) & 1u) << 1))); je_u8(e, 0x8D);
  je_u8(e, (UINT8)(((hr & 7u) << 3) | 0x04u)); je_u8(e, (UINT8)(((idx & 7u) << 3) | 0x05u)); je_u32(e, (UINT32)addr); }
/* ── REX 안전 레지스터 셋 ── */
static void jd_mov_rr32(jit_emit_t *e, UINT8 dst, UINT8 src)              /* mov r32, r32 (REX.R/B) */
{ je_rex_b(e, 4u, src, dst); je_u8(e, 0x89); je_modrm_rr(e, src, dst); }
static void jd_add_rr64(jit_emit_t *e, UINT8 dst, UINT8 src)              /* add r64, r64 (REX.W/R/B) */
{ je_rex_b(e, 8u, src, dst); je_u8(e, 0x01); je_modrm_rr(e, src, dst); }
static void jd_cmp_m8_i(jit_emit_t *e, UINT8 base, int disp, UINT8 imm)   /* cmp byte [base+disp], imm8 */
{ je_rex_b(e, 4u, 0, base); je_u8(e, 0x80); je_modrm_d(e, 7, base, disp); je_u8(e, imm); }
static void jd_cmp_m64_i8(jit_emit_t *e, UINT8 base, int disp, UINT8 imm) /* cmp qword [base+disp], imm8 */
{ je_rex_b(e, 8u, 0, base); je_u8(e, 0x83); je_modrm_d(e, 7, base, disp); je_u8(e, imm); }
static void jd_test_m8_i(jit_emit_t *e, UINT8 base, int disp, UINT8 imm)  /* test byte [base+disp], imm8 */
{ je_rex_b(e, 4u, 0, base); je_u8(e, 0xF6); je_modrm_d(e, 0, base, disp); je_u8(e, imm); }
static void jd_and_m8_i(jit_emit_t *e, UINT8 base, int disp, UINT8 imm)   /* and byte [base+disp], imm8 */
{ je_rex_b(e, 4u, 0, base); je_u8(e, 0x80); je_modrm_d(e, 4, base, disp); je_u8(e, imm); }
static void jd_add_m32_r(jit_emit_t *e, UINT8 base, int disp, UINT8 src)  /* add [base+disp], r32 */
{ je_rex_b(e, 4u, src, base); je_u8(e, 0x01); je_modrm_d(e, src, base, disp); }
static void jd_inc_m32(jit_emit_t *e, UINT8 base, int disp)               /* inc dword [base+disp] */
{ je_rex_b(e, 4u, 0, base); je_u8(e, 0xFF); je_modrm_d(e, 0, base, disp); }
static void jd_inc_r32(jit_emit_t *e, UINT8 hr)                           /* inc r32 */
{ je_rex_b(e, 4u, 0, hr); je_u8(e, 0xFF); je_modrm_ext(e, 0, hr); }
static void jd_dec_r32(jit_emit_t *e, UINT8 hr)                           /* dec r32 */
{ je_rex_b(e, 4u, 0, hr); je_u8(e, 0xFF); je_modrm_ext(e, 1, hr); }
static void jd_add_r64_i8(jit_emit_t *e, UINT8 hr, UINT8 imm)             /* add r64, imm8 */
{ je_rex_b(e, 8u, 0, hr); je_u8(e, 0x83); je_modrm_ext(e, 0, hr); je_u8(e, imm); }
static void jd_load_idx4(jit_emit_t *e, UINT8 dst, UINT8 base, UINT8 idx) /* mov r32, [base + idx*4] */
{ je_u8(e, (UINT8)(0x40u | (((dst >> 3) & 1u) << 2) | (((idx >> 3) & 1u) << 1) | ((base >> 3) & 1u)));
  je_u8(e, 0x8B); je_u8(e, (UINT8)(((dst & 7u) << 3) | 0x04u)); je_u8(e, (UINT8)(0x80u | ((idx & 7u) << 3) | (base & 7u))); }
static void jd_load_idx8_64(jit_emit_t *e, UINT8 dst, UINT8 base, UINT8 idx) /* mov r64, [base + idx*8] */
{ je_u8(e, (UINT8)(0x48u | (((dst >> 3) & 1u) << 2) | (((idx >> 3) & 1u) << 1) | ((base >> 3) & 1u)));
  je_u8(e, 0x8B); je_u8(e, (UINT8)(((dst & 7u) << 3) | 0x04u)); je_u8(e, (UINT8)(0xC0u | ((idx & 7u) << 3) | (base & 7u))); }
static void jd_load_idx1_32(jit_emit_t *e, UINT8 dst, UINT8 base, UINT8 idx) /* mov r32, [base + idx*1] */
{ UINT8 rex = (UINT8)(0x40u | (((dst >> 3) & 1u) << 2) | (((idx >> 3) & 1u) << 1) | ((base >> 3) & 1u));
  if (rex != 0x40u) je_u8(e, rex);
  je_u8(e, 0x8B); je_u8(e, (UINT8)(((dst & 7u) << 3) | 0x04u)); je_u8(e, (UINT8)(((idx & 7u) << 3) | (base & 7u))); }
static void jd_cmp_r32_m0(jit_emit_t *e, UINT8 r, UINT8 base)             /* cmp r32, [base] (disp8 0) */
{ je_rex_b(e, 4u, r, base); je_u8(e, 0x3B); je_modrm_d(e, r, base, 0); }
static void jd_jcc_back(jit_emit_t *e, UINT8 cc, UINT32 target)
{ je_u8(e, 0x0F); je_u8(e, (UINT8)(0x80u + (cc & 0xFu))); je_u32(e, (UINT32)((INT32)target - (INT32)(e->len + 4u))); }
static void jd_jmp_back(jit_emit_t *e, UINT32 target)
{ je_u8(e, 0xE9); je_u32(e, (UINT32)((INT32)target - (INT32)(e->len + 4u))); }

/* 여러 자리에서 OUT 으로 뛴다 — 자리를 모아 뒀다가 OUT 이 나온 뒤 한 번에 패치 */
#define JD_OUT_MAX 40u
typedef struct { UINT32 at[JD_OUT_MAX]; unsigned n; } jd_outs_t;
static void jd_out(jit_emit_t *e, jd_outs_t *o, UINT8 cc)
{ if (o->n < JD_OUT_MAX) o->at[o->n++] = je_jcc_fwd(e, cc); else e->overflow = 1; }
/* ★§link census — 드라이버가 «어느» OUT 자리에서 나왔나 (자리번호 = `jd_out` 을 낸 순서).  자리마다 차가운 스텁
 *   `mov byte [abs32], i ; jmp OUT` 을 두고 조건 분기가 그리로 간다 — 히트 경로는 바이트 하나 안 는다.
 *   C 가 `JIT_STATS=link` 에서 읽는다 (드라이버 주석의 자리 순서가 번호표다). */
UINT8 g_jit_drv_out_site;

/* `UINT32 jit_driver(jit_cpu_t *c, jit_block_t *b)` — 첫 블록은 C 가 조회/번역해 넘긴다; 돌아올 때 EAX = 나온
 * 블록의 이탈값(ESI 규약 그대로), «나온 블록» 은 `[rbp+JIT_CUR_DISP]`, 홉 계수는 `jit_vcpu_t.hops/hop_insns`. */
typedef UINT32 (JIT_ABI *jit_driver_fn)(jit_cpu_t *c, jit_block_t *b);   /* §jit-abi — emitted code: RDI=c · RSI=b */
static jit_driver_fn g_jit_driver;
static UINT8        *g_jit_driver_page;
/* g_jit_link_on — jit.c 머리에 선언 (하트비트가 먼저 읽는다): JIT_LINK (기본 1) ∧ 디버그 축 전부 꺼짐 ∧ abs32 */
static UINT32        g_jit_driver_len;

/* ★§link-tlbfill — 드라이버 조회의 TLB 미스(항목 무효·태그 불일치)를 C 로 «나가지» 않고 채운다.  DOS 익스텐더의 모드
 *   전환(A20·CR3·PG)이 초당 수백 번 TLB 를 통째로 비우면, 그 뒤 처음 만나는 코드 페이지마다 체인이 끊겼다 (Quake:
 *   C 진입의 ≈25 %).  `xlate` 가 워크하고 채운다 — 1 은 «주 항목이 이제 이 페이지다» 일 때만이라 되돌아간 검사가
 *   반드시 통과한다 (무한 반복 없음).  폴트·장치 프레임은 0 이거나 다음 검사에서 걸려 종전대로 C 로 간다. */
JIT_ABI static UINT32 jit_drv_tlb_fill(jit_cpu_t *c, UINT32 lin)
{
    JIT_XMM_GUARD_C(c);                                   /* §xmm-res — 번역 코드가 부르는 C 입구 */
    UINT32 pa, pg = lin >> 12;
    const tlb_ent_t *t;
    g_jit_drv_tlb_fills++;
    if (!xlate(c, lin, 1, &pa)) return 0u;
    t = &g_tlb[TLB_IDX(pg)];
    return (t->valid && t->tag == pg) ? 1u : 0u;
}
/* ── 모드 워드를 asm 으로 다시 센다 — `jit_mode_compute` 그대로 (PE·VM·CS.D·CPL3·AC·FLAT·Z0·ZD · 창 노브면 PG) + 창의 GS base.
 *   스크래치 R9~R11 뿐 · 플래그를 깬다.  드라이버의 홉과 §gl 검사 루틴(GLCHK)이 같은 바이트를 낸다. ── */
static void jd_emit_mode_compute(jit_emit_t *e)
{
    const int SEG = (int)offsetof(jit_cpu_t, seg), SZ = (int)sizeof(vm_seg_t);
    const int O_ATTR = (int)offsetof(vm_seg_t, attrib), O_LIM = (int)offsetof(vm_seg_t, limit), O_BASE = (int)offsetof(vm_seg_t, base);
    je_alu_rr(e, JALU_XOR, 4, JR_R9, JR_R9);                                             /* r9d = 0 (모드) */
    /* PE (cr0 bit 0) → bit 1 */
    je_loadzx8(e, JR_R10, JR_BASE, (int)offsetof(jit_cpu_t, cr0));
    je_alu_ri(e, JALU_AND, 4, JR_R10, 1u); je_shift_ri(e, 4, 4, JR_R10, 1); je_alu_rr(e, JALU_OR, 4, JR_R9, JR_R10);
    /* VM (rflags bit 17) → bit 2 */
    je_loadzx8(e, JR_R10, JR_BASE, (int)offsetof(jit_cpu_t, rflags) + 2);
    je_alu_ri(e, JALU_AND, 4, JR_R10, 2u); je_shift_ri(e, 4, 4, JR_R10, 1); je_alu_rr(e, JALU_OR, 4, JR_R9, JR_R10);
    /* CS.D (attrib bit 10) → bit 0 */
    je_loadzx16(e, JR_R10, JR_BASE, SEG + VM_SEG_CS * SZ + O_ATTR);
    je_shift_ri(e, 5, 4, JR_R10, 10); je_alu_ri(e, JALU_AND, 4, JR_R10, 1u); je_alu_rr(e, JALU_OR, 4, JR_R9, JR_R10);
    /* CPL3 → bit 5 ; AC = cr0.AM(18) ∧ rflags.AC(18) ∧ CPL3 → bit 3 */
    je_alu_rr(e, JALU_XOR, 4, JR_R11, JR_R11);                                           /* r11d = AC (부류 뒤에 접는다 — §eu-axis) */
    jd_cmp_m8_i(e, JR_BASE, (int)offsetof(jit_cpu_t, cpl), 3);
    { UINT32 notcpl3 = je_jcc_fwd(e, 0x5);
      je_alu_ri(e, JALU_OR, 4, JR_R9, JIT_MODE_CPL3);
      je_loadzx8(e, JR_R10, JR_BASE, (int)offsetof(jit_cpu_t, cr0) + 2);            /* cr0 bit 18 = 바이트 2 비트 2 */
      je_loadzx8(e, JR_R11, JR_BASE, (int)offsetof(jit_cpu_t, rflags) + 2);         /* rflags bit 18 = 바이트 2 비트 2 */
      je_alu_rr(e, JALU_AND, 4, JR_R11, JR_R10); je_alu_ri(e, JALU_AND, 4, JR_R11, 4u);
      je_shift_ri(e, 4, 4, JR_R11, 1);                                                   /* 4 → 8 = JIT_MODE_AC (r11 에 둔다) */
      je_patch_fwd(e, notcpl3); }
    /* FLAT = PE ∧ ¬VM ∧ ES·SS·DS 가 flat (base 0 · limit 4G−1 · (attrib & 0x9E) == 0x92) ∧ SS.D → bit 4 (한계만 아니면 Z0 → bit 6 ·
     *   셋 다 아래로 확장이면 ZD → 두 비트 다)
     *   ★`jit_mode_compute` (jit_engine.h) 의 사본이다 — 규칙을 바꾸면 여기도.  JIT_STATS 의 모드 대조가 둘이
     *   어긋나면 «모드 워드 낡음» 으로 멈춘다. */
    jd_mov_rr32(e, JR_R10, JR_R9); je_alu_ri(e, JALU_AND, 4, JR_R10, JIT_MODE_PE | JIT_MODE_VM);
    je_alu_ri(e, JALU_CMP, 4, JR_R10, JIT_MODE_PE);
    /* ★§z0-axis — 같은 셋이 base 0 · 속성 · SS.D 까지 맞으면 Z0, 거기에 한계도 셋 다 4G−1 이면 FLAT (배타) */
    { UINT32 noflat = je_jcc_fwd(e, 0x5); UINT32 nf[10], nl[3], z0d; unsigned nfn = 0, nln = 0;
      static const int segs[3] = { VM_SEG_ES, VM_SEG_SS, VM_SEG_DS };
      for (unsigned q = 0; q < 3u; q++) {
          jd_cmp_m64_i8(e, JR_BASE, SEG + segs[q] * SZ + O_BASE, 0);        nf[nfn++] = je_jcc_fwd(e, 0x5);
          je_loadzx16(e, JR_R10, JR_BASE, SEG + segs[q] * SZ + O_ATTR);
          je_alu_ri(e, JALU_AND, 4, JR_R10, 0x9Eu); je_alu_ri(e, JALU_CMP, 4, JR_R10, 0x92u);
          nf[nfn++] = je_jcc_fwd(e, 0x5);
          if (segs[q] == VM_SEG_SS) {                                            /* SS.D — 스택 폭이 번역 시간 상수 (32) */
              je_loadzx16(e, JR_R10, JR_BASE, SEG + segs[q] * SZ + O_ATTR);
              je_alu_ri(e, JALU_AND, 4, JR_R10, VM_SEG_ATTR_DB);
              nf[nfn++] = je_jcc_fwd(e, 0x4);                                   /* D=0 → FLAT 아님 */
          }
      }
      for (unsigned q = 0; q < 3u; q++) {                                        /* 셋 다 Z0 — 한계가 다 4G−1 인가 */
          je_u8(e, 0x83); je_modrm_d(e, 7, JR_BASE, SEG + segs[q] * SZ + O_LIM); je_u8(e, 0xFF);   /* cmp dword [limit], -1 */
          nl[nln++] = je_jcc_fwd(e, 0x5);
      }
      je_alu_ri(e, JALU_OR, 4, JR_R9, JIT_MODE_FLAT);
      z0d = je_jmp_fwd(e);
      for (unsigned q = 0; q < nln; q++) je_patch_fwd(e, nl[q]);
      je_alu_ri(e, JALU_OR, 4, JR_R9, JIT_MODE_Z0);
      je_patch_fwd(e, z0d);
      {   UINT32 done = je_jmp_fwd(e), nz[12]; unsigned nzn = 0;
          /* nf 열 (세그먼트 3 × 검사 2 + SS.D) — Z0 가 아니면 §zd-axis: 셋 다 base 0 · 아래로 확장 데이터 · B=1 이면 ZD */
          for (unsigned q = 0; q < nfn; q++) je_patch_fwd(e, nf[q]);
          for (unsigned q = 0; q < 3u; q++) {
              jd_cmp_m64_i8(e, JR_BASE, SEG + segs[q] * SZ + O_BASE, 0);    nz[nzn++] = je_jcc_fwd(e, 0x5);
              je_loadzx16(e, JR_R10, JR_BASE, SEG + segs[q] * SZ + O_ATTR);
              je_alu_ri(e, JALU_AND, 4, JR_R10, 0x9Eu | VM_SEG_ATTR_DB);
              je_alu_ri(e, JALU_CMP, 4, JR_R10, 0x96u | VM_SEG_ATTR_DB);   nz[nzn++] = je_jcc_fwd(e, 0x5);
              if (g_zdw_on) {                                                   /* §zdw — 한계 ≤ JIT_ZDW_LIMMAX (`jit_seg_is_zd_data`) */
                  je_u8(e, 0x81); je_modrm_d(e, 7, JR_BASE, SEG + segs[q] * SZ + O_LIM); je_u32(e, JIT_ZDW_LIMMAX);   /* cmp dword [limit], imm32 */
                  nz[nzn++] = je_jcc_fwd(e, 0x7);                               /* ja → ZD 아님 */
              }
          }
          je_alu_ri(e, JALU_OR, 4, JR_R9, JIT_MODE_ZD);
          {   UINT32 zdone = je_jmp_fwd(e), ne[4]; unsigned nen = 0;
              for (unsigned q = 0; q < nzn; q++) je_patch_fwd(e, nz[q]);
              /* §eu-axis — 셋 다 평탄 · Z0 · ZD 가 아니면: SS 가 expand-up 쓰기 데이터 ∧ ES · DS 가 아래로 확장 데이터가 아니면 EU
               *   (SS.D 로 EU32 · EU16) — `jit_mode_compute` 와 같은 식 */
              je_loadzx16(e, JR_R10, JR_BASE, SEG + VM_SEG_SS * SZ + O_ATTR);
              je_alu_ri(e, JALU_AND, 4, JR_R10, 0x9Eu); je_alu_ri(e, JALU_CMP, 4, JR_R10, 0x92u);
              ne[nen++] = je_jcc_fwd(e, 0x5);
              for (unsigned q = 0; q < 3u; q += 2u) {                          /* ES · DS */
                  je_loadzx16(e, JR_R10, JR_BASE, SEG + segs[q] * SZ + O_ATTR);
                  je_alu_ri(e, JALU_AND, 4, JR_R10, 0x9Cu); je_alu_ri(e, JALU_CMP, 4, JR_R10, 0x94u);
                  ne[nen++] = je_jcc_fwd(e, 0x4);
              }
              je_loadzx16(e, JR_R10, JR_BASE, SEG + VM_SEG_SS * SZ + O_ATTR);
              je_alu_ri(e, JALU_AND, 4, JR_R10, VM_SEG_ATTR_DB);
              {   UINT32 d0 = je_jcc_fwd(e, 0x4);
                  je_alu_ri(e, JALU_OR, 4, JR_R9, JIT_MODE_EU32);
                  UINT32 d1 = je_jmp_fwd(e);
                  je_patch_fwd(e, d0);
                  je_alu_ri(e, JALU_OR, 4, JR_R9, JIT_MODE_EU16);
                  je_patch_fwd(e, d1); }
              for (unsigned q = 0; q < nen; q++) je_patch_fwd(e, ne[q]);
              je_patch_fwd(e, zdone); }
          je_patch_fwd(e, done); }
      je_patch_fwd(e, noflat); }
    {   /* §eu-axis — AC 를 접는다: Z0 · ZD · EU (Z0 비트) 면 부류를 비우고 «일반 + AC» · 일반 · FLAT 이면 AC 만 */
        UINT32 noac, noz;
        je_test_rr(e, 4, JR_R11, JR_R11); noac = je_jcc_fwd(e, 0x4);
        je_test_ri(e, 4, JR_R9, JIT_MODE_Z0); noz = je_jcc_fwd(e, 0x4);
        je_alu_ri(e, JALU_AND, 4, JR_R9, ~(UINT32)JIT_MODE_SEGCLS);
        je_patch_fwd(e, noz);
        je_alu_rr(e, JALU_OR, 4, JR_R9, JR_R11);
        je_patch_fwd(e, noac); }
    if (g_win_on) {                                                                 /* §win0 — PG (cr0 비트 31 = 바이트 3 비트 7) → bit 7 */
        je_loadzx8(e, JR_R10, JR_BASE, (int)offsetof(jit_cpu_t, cr0) + 3);
        je_alu_ri(e, JALU_AND, 4, JR_R10, JIT_MODE_PG); je_alu_rr(e, JALU_OR, 4, JR_R9, JR_R10);
    }
    je_store_d(e, JR_R9, 1, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode));          /* c->jit_mode = m */
    je_u8(e, 0xC6); je_modrm_d(e, 0, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode_dirty)); je_u8(e, 0);   /* dirty = 0 */
    if (g_win_vm) {                                                                 /* §ring0 B2 — GS base = 이 모드의 창 */
        je_loadzx8(e, JR_R10, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode));
        je_shift_ri(e, 5, 4, JR_R10, 5u); je_alu_ri(e, JALU_AND, 4, JR_R10, 5u);   /* JIT_WIN_GS_IX — 플래그는 위 모드 계산이 이미 깼다 */
        /* §zdw — ZD ∧ CPL3 ∧ PG 면 7 (ZD 창 · 꺼진 판은 g_win_gs[7] = 사용자 창) */
        je_loadzx8(e, JR_R11, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode));
        je_alu_ri(e, JALU_AND, 4, JR_R11, JIT_MODE_ZDW_M); je_alu_ri(e, JALU_CMP, 4, JR_R11, JIT_MODE_ZDW_V);
        je_mov_imm(e, JR_R11, 7u);
        je_u8(e, 0x45); je_u8(e, 0x0F); je_u8(e, 0x44); je_u8(e, 0xD3);          /* cmove r10d, r11d */
        je_u8(e, 0x4E); je_u8(e, 0x8B); je_u8(e, 0x14); je_u8(e, 0xD5); je_u32(e, (UINT32)(UINTN)g_win_gs);   /* mov r10, [r10*8 + g_win_gs] */
        jd_mov_abs_r64(e, (UINT64)(UINTN)&g_win_gs_cur, JR_R10);
        je_u8(e, 0xF3); je_u8(e, 0x49); je_u8(e, 0x0F); je_u8(e, 0xAE); je_u8(e, JIT_WSEG_WRBASE_MODRM);       /* wrgsbase r10 (§win-fs: wrfsbase) */
    }
}
/* ══ ★§gl — 칸 출구 (jit.c §gl 머리) ════════════════════════════════════════════════════════════════════════════ */
static void jit_gl_cell_reset(jit_gl_cell_t *c)
{
    c->rip  = 0xFFFFFFFFu; c->base = 0u; c->frame = 0u; c->gpa = 0u; c->a20 = 0u;   /* 열쇠만 (채움 칸 pad_ 는 아무도 안 읽는다) */
    c->tlb  = (UINT32)(UINTN)&g_gl_dummy_tlb; c->tsb = 0u;
    c->slot = (UINT32)(UINTN)&g_gl_dummy_blk;
    c->pex  = (UINT32)(UINTN)&g_gl_dummy_pex;
    c->kep  = g_blk_kill_ep - 1u; c->fn = 0u; c->mode = 0u;                         /* §gl-fast — 빠른 길은 rip 에서 이미 빗나간다 */
}
/* 블록 꼬리의 칸 출구.  들어올 때: 종결자가 rip 을 썼다 · 플래그 죽음.  모양:
 *   [집 되올림] [§pacer 청구 (≥2 면 소진 검사)] mov edi, 칸 ; call [GLCHK] ; jmp [r8 + fn] ; EXIT: mov esi, ninsn ; ret [소진: …]
 * ★GLCHK 는 맞든 빗나가든 출구로 정상 `ret` 한다 — 빗나가면 `[r8+fn]` 이 EXIT(= 복귀 주소 + 4, `jmp [r8+disp8]` 의 길이)를 짚게 한다.
 *   call/ret 짝을 안 깨야 복귀 예측이 안 밀린다.
 * ★자리가 모자라면(꼬리 예약 끝) 안 낸다 — 호출처가 오늘의 출구를 낸다. */
#define JIT_GL_SITE_ROOM 128u
/* 칸 하나를 잡는다 (스텝 캐시 블록 · 자리 모자람이면 NULL) — 바이트는 jem (`gl_site` · 엣지 팔의 `tail_arm`) */
static jit_gl_cell_t *jit_gl_take(const jit_emit_t *e, const jit_block_t *b)
{
    jit_gl_cell_t *cell;
    if (!g_jit_gl_on || b < g_jit_cache || b >= g_jit_cache + g_jit_cache_n) return (jit_gl_cell_t *)0;   /* 스텝 캐시 블록은 칸이 없다 */
    if (e->len + JIT_GL_SITE_ROOM > e->cap) return (jit_gl_cell_t *)0;
    cell = &g_gl_cells[g_gl_next]; g_gl_next = (g_gl_next + 1u) & (GL_POOL_N - 1u);
    jit_gl_cell_reset(cell);
    return cell;
}
static BOOLEAN jit_emit_gl(jit_emit_t *e, const jit_block_t *b, UINT32 ninsn, UINT32 cyc)
{
    jit_gl_cell_t *const cell = jit_gl_take(e, b);
    if (!cell) return FALSE;
    const unsigned ras = (g_ras_on && g_ras_term_ret) ? 1u : 0u;      /* ★§ras — near RET 은 GLCHK_RAS (꼭대기의 복귀 칸) */
    UINT8 fl_dead = 0u;                                               /* 들어올 때 플래그 죽음 (위) — §pace-sub 는 한 명령으로 청구 */
    (void)jem_gl_site_tab[JEM_PC][ras](e, &fl_dead, (UINT32)(UINTN)cell, cyc, ninsn);
    return TRUE;
}
_Static_assert(offsetof(jit_block_t, fn) < 128u, "§gl — jmp [r8 + disp8]");
/* GLCHK — RDI = 칸.  맞으면 R8 = 목표 블록 · 호스트 플래그 = 게스트 · `ret` (출구의 `jmp [r8+fn]` 로).  빗나가면 칸을 `g_jit_lq_pend` 에
 *   적고 «`[r8+fn]` = 출구의 EXIT» 가 되게 R8 을 맞춰 `ret` — 출구가 자기 이탈값으로 드라이버에 돌아간다.  스크래치 RSI·R8~R11 뿐.
 *   ★드라이버 홉의 판정과 «같은 사실» 을 본다 (나열은 jit.c §gl 머리).  홉의 전역 넷 지우기(폴트·side-exit·selfmod·sp_undo)는 엣지처럼 안 한다
 *   — 세우는 자리는 전부 «나가는 길» 이고 sp_undo 는 목표의 머리가 지운다. */
static void jd_emit_glchk(jit_emit_t *e)
{
    const int CS_LIMIT = (int)offsetof(jit_cpu_t, seg) + VM_SEG_CS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, limit);
    const int CS_BASE  = (int)offsetof(jit_cpu_t, seg) + VM_SEG_CS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base);
    UINT32 miss[24], dirty, back, pg0, slotj; unsigned nm = 0, q;
#define GL_MISS(cc) do { miss[nm++] = je_jcc_fwd(e, (cc)); } while (0)
    je_load_d(e, JR_RSI, 4, JR_BASE, (int)offsetof(jit_cpu_t, rip));                       /* esi = rip (하위 32) */
    je_alu_rm(e, JALU_CMP, 4, JR_RSI, JR_RDI, GLC_RIP);                       GL_MISS(0x5);
    jd_cmp_m8_i(e, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode_dirty), 0);     dirty = je_jcc_fwd(e, 0x5);   /* 겹의 far 이동 */
    back = e->len;
    je_load_d(e, JR_R8, 4, JR_BASE, CS_BASE);
    je_alu_rm(e, JALU_CMP, 4, JR_R8, JR_RDI, GLC_BASE);                       GL_MISS(0x5);
    je_alu_rm(e, JALU_CMP, 4, JR_RSI, JR_BASE, CS_LIMIT);                     GL_MISS(0x7);   /* ja — 한계 밖은 드라이버(→ C 의 #GP) */
    jd_test_m8_i(e, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode), JIT_MODE_PG); pg0 = je_jcc_fwd(e, 0x4);
    /* PG — 선형 페이지가 칸의 TLB 항목의 «읽기 태그» 이고(유효·대형 아님·RAM·A 가 접혀 있다) 프레임이 같다 */
    je_alu_rr(e, JALU_ADD, 4, JR_R8, JR_RSI); je_alu_ri(e, JALU_AND, 4, JR_R8, 0xFFFFF000u);
    jd_mov_r32_abs(e, JR_R9, (UINT64)(UINTN)&g_tlb_base);                     /* §tlb-ctx — 칸의 항목이 지금 벌의 것인가 */
    je_alu_rm(e, JALU_CMP, 4, JR_R9, JR_RDI, GLC_TSB);                        GL_MISS(0x5);
    je_load_d(e, JR_R9, 4, JR_RDI, GLC_TLB);
    je_alu_rm(e, JALU_CMP, 4, JR_R8, JR_R9, (int)offsetof(tlb_ent_t, tag_rs)); GL_MISS(0x5);
    je_load_d(e, JR_R10, 4, JR_RDI, GLC_FRAME);
    je_alu_rm(e, JALU_CMP, 4, JR_R10, JR_R9, (int)offsetof(tlb_ent_t, frame)); GL_MISS(0x5);
    slotj = je_jmp_fwd(e);
    je_patch_fwd(e, pg0);                                                      /* PG=0 — gpa = 선형 & A20 */
    jd_mov_r32_abs(e, JR_R9, (UINT64)(UINTN)&g_a20_mask);
    je_alu_rm(e, JALU_CMP, 4, JR_R9, JR_RDI, GLC_A20);                        GL_MISS(0x5);
    je_patch_fwd(e, slotj);
    /* ★§gl-fast — 채운 뒤 죽은 블록이 없고 (`g_blk_kill_ep`) 모드가 채울 때의 목표 모드면 슬롯의 블록은 채울 때 그 블록이다 — 블록 구조체를
     *   안 짚는다 (그 줄의 미스가 GLCHK 시간의 몫이었다).  R8 = 칸의 fn 칸 − fn 오프셋 → 출구의 `jmp [r8 + fn]` 이 칸을 짚는다. */
    {   UINT32 slow1, slow2;
        jd_mov_r32_abs(e, JR_R9, (UINT64)(UINTN)&g_blk_kill_ep);
        je_alu_rm(e, JALU_CMP, 4, JR_R9, JR_RDI, GLC_KEP);                    slow1 = je_jcc_fwd(e, 0x5);
        je_loadzx8(e, JR_R9, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode));
        je_alu_rm(e, JALU_CMP, 1, JR_R9, JR_RDI, GLC_MODE);                   slow2 = je_jcc_fwd(e, 0x5);
        jd_cmp_abs_i8(e, (UINT64)(UINTN)&g_jit_exit, 0);                      GL_MISS(0x5);   /* 초인종 → 드라이버가 OUT */
        jd_mov_r32_abs(e, JR_R9, (UINT64)(UINTN)&g_cpw_epoch);                /* §page-exec 도장 */
        je_load_d(e, JR_R10, 4, JR_RDI, GLC_PEX);
        je_store_d(e, JR_R9, 4, JR_R10, 0);
        je_lea_d64(e, JR_R8, JR_RDI, GLC_FN - (int)offsetof(jit_block_t, fn));
        je_load_flags(e, JIT_RFLAGS_DISP);
        je_u8(e, 0xC3);
        je_patch_fwd(e, slow1); je_patch_fwd(e, slow2); }
    /* 슬롯의 열쇠 — 드라이버 조회의 비교 다섯 그대로 (목표가 죽었거나 슬롯이 딴 블록이면 여기서 빗나간다) */
    je_load_d(e, JR_R8, 4, JR_RDI, GLC_SLOT);
    je_load_d(e, JR_R9, 4, JR_RDI, GLC_GPA);
    je_alu_rm(e, JALU_CMP, 4, JR_R9, JR_R8, (int)offsetof(jit_block_t, tag)); GL_MISS(0x5);
    je_alu_rm(e, JALU_CMP, 4, JR_RSI, JR_R8, (int)offsetof(jit_block_t, rip)); GL_MISS(0x5);
    je_loadzx8(e, JR_R9, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode));
    je_alu_rm(e, JALU_CMP, 1, JR_R9, JR_R8, (int)offsetof(jit_block_t, mode)); GL_MISS(0x5);
    jd_cmp_m8_i(e, JR_R8, (int)offsetof(jit_block_t, valid), 0);             GL_MISS(0x4);
    jd_mov_r32_abs(e, JR_R9, (UINT64)(UINTN)&g_dc_gen);
    je_alu_rm(e, JALU_CMP, 4, JR_R9, JR_R8, (int)offsetof(jit_block_t, gen));  GL_MISS(0x5);
    je_loadzx8(e, JR_R9, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode)); je_store_d(e, JR_R9, 1, JR_RDI, GLC_MODE);   /* §gl-fast — 칸을 새로 */
    je_load_d(e, JR_R9, 8, JR_R8, (int)offsetof(jit_block_t, fn)); je_store_d(e, JR_R9, 8, JR_RDI, GLC_FN);
    jd_mov_r32_abs(e, JR_R9, (UINT64)(UINTN)&g_blk_kill_ep); je_store_d(e, JR_R9, 4, JR_RDI, GLC_KEP);
    jd_cmp_abs_i8(e, (UINT64)(UINTN)&g_jit_exit, 0);                          GL_MISS(0x5);   /* 초인종 → 드라이버가 OUT */
    jd_mov_r32_abs(e, JR_R9, (UINT64)(UINTN)&g_cpw_epoch);                    /* §page-exec 도장 */
    je_load_d(e, JR_R10, 4, JR_RDI, GLC_PEX);
    je_store_d(e, JR_R9, 4, JR_R10, 0);
    je_load_flags(e, JIT_RFLAGS_DISP);                                        /* §flags-resident — 목표의 진입 계약 (RSI 만 깬다) */
    je_u8(e, 0xC3);
    /* 모드가 더럽다 (far/int/iret 의 겹) — 드라이버 홉의 그 일: 다시 세고 · TF·그림자면 드라이버로 · RF 지우기 */
    je_patch_fwd(e, dirty);
    jd_emit_mode_compute(e);
    jd_test_m8_i(e, JR_BASE, (int)offsetof(jit_cpu_t, rflags) + 1, 0x01);    GL_MISS(0x5);   /* TF */
    jd_cmp_m8_i(e, JR_BASE, (int)offsetof(jit_cpu_t, int_shadow), 0);         GL_MISS(0x5);
    jd_and_m8_i(e, JR_BASE, (int)offsetof(jit_cpu_t, rflags) + 2, 0xFE);                     /* RF */
    jd_jmp_back(e, back);
    /* 빗나감 — 칸을 적고 블록의 이탈값으로 드라이버에 */
    for (q = 0; q < nm; q++) je_patch_fwd(e, miss[q]);
    jd_mov_abs_r64(e, (UINT64)(UINTN)&g_jit_lq_pend, JR_RDI);
    je_load_d(e, JR_R8, 8, JR_RSP, 0);                                        /* r8 = 복귀 주소 (출구의 `jmp [r8+fn]`) */
    je_lea_d64(e, JR_R8, JR_R8, 4);                                           /* + 4 = EXIT */
    jd_mov_abs_r64(e, (UINT64)(UINTN)&g_gl_exit_tmp, JR_R8);
    je_u8(e, 0x41); je_u8(e, 0xB8); je_u32(e, (UINT32)((UINTN)&g_gl_exit_tmp - offsetof(jit_block_t, fn)));   /* mov r8d, &tmp − fn */
    je_u8(e, 0xC3);
#undef GL_MISS
}
static void jit_build_driver(void)
{
    jd_outs_t outs; outs.n = 0;
    UINT32 loop_at, tlbchk_at, miss_site[2], hit_at, mode_entry;
    UINT32 edgechk_site, edgechk_ret, link_site, link_ret;   /* §link-now — 바깥 자리 둘 */
    const int CS_LIMIT = (int)offsetof(jit_cpu_t, seg) + VM_SEG_CS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, limit);
    const int CS_BASE  = (int)offsetof(jit_cpu_t, seg) + VM_SEG_CS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base);
    g_jit_driver_page = (UINT8 *)(UINTN)pmm_alloc_pages(2u);
    if (!g_jit_driver_page) jit_strict_die("드라이버", "RWX 페이지를 못 얻었다");
    jit_emit_t e = { g_jit_driver_page, 0, 8192u, 0, 0, 0 };
    __builtin_memset(&e, 0, sizeof e); e.buf = g_jit_driver_page; e.cap = 8192u;
    /* ── 프롤로그: 콜리-세이브 여섯 (RBP·RBX·R12~R15 — 집이 그 위에서 산다).  진입 ≡ 8 → 6 push → ≡ 8 ── */
    je_push_reg(&e, JR_RBX); je_push_reg(&e, JR_RBP);                                          /* 콜리-세이브 보존 (집·base) */
    je_push_reg(&e, JR_R12); je_push_reg(&e, JR_R13); je_push_reg(&e, JR_R14); je_push_reg(&e, JR_R15);   /* 〃 */
    je_mov_rr64(&e, JR_RBP, JR_RDI);                                        /* rbp = c (JR_BASE) */
    je_store_d(&e, JR_RSI, 8, JR_BASE, JIT_CUR_DISP);                       /* [cur] = b */
    jd_mov_abs32_i(&e, (UINT64)(UINTN)&g_jit_lq_pend, 0);                   /* §link-now — 앞 실행의 대기 엣지는 C 가 이미 처리했다 */
    je_load_homes(&e);                                                      /* 집 여덟 «한 번» (호스트 플래그 불변) */
    /* ── LOOP: rsi = b ────────────────────────────────────────────────────────────────────────── */
    loop_at = e.len;
    /* ★§flags-resident — 블록 진입 계약: 호스트 EFLAGS = 게스트 산술 플래그.  홉에서는 죽어 있다(블록 출구가 파일로
     *   내렸다) — 부르기 직전에 올린다.  `je_load_flags` 가 RSI 를 RAX 대피에 쓰므로 b 는 RDI 로 옮긴다
     *   (`je_call_mem_d` 는 REX 를 안 낸다 — base 는 하위 레지스터여야 한다). */
    je_mov_rr64(&e, JR_RDI, JR_RSI);
    je_u8(&e, 0x4C); je_u8(&e, 0x8D); je_u8(&e, 0x5C); je_u8(&e, 0x24); je_u8(&e, 0xF8);   /* lea r11, [rsp-8] */
    je_store_d(&e, JR_R11, 8, JR_BASE, JIT_EXIT_RSP_DISP);                 /* §exit-rsp — 블록 진입 RSP (공용 기계의 bail 이 되돌린다) */
    je_load_flags(&e, JIT_RFLAGS_DISP);
    je_call_mem_d(&e, JR_RDI, (int)offsetof(jit_block_t, fn));             /* call [b.fn] — 블록 진입 RSP ≡ 0 */
    jd_mov_rr32(&e, JR_RDI, JR_RSI);                                        /* edi = 이탈값 (done · 종류 · 출구 사이클) */
    if (g_pace_on) {
        /* ★§pacer — 출구 사이클은 이탈값에 실려 온다 (`JIT_RET_CYC` — 출구가 즉치로 굽거나 스텁이 표에서 읽었다 · 엣지·STALE 은 0).
         *   떼어 두고 이탈값엔 done·종류만 남긴다 — 아래 판정과 C(OUT)가 보는 값은 페이서와 무관하다. */
        jd_mov_rr32(&e, JR_R11, JR_RDI);
        je_shift_ri(&e, 5, 4, JR_R11, (UINT8)JIT_RET_CYC_SHIFT);                    /* r11d = 출구 사이클 */
        je_alu_ri(&e, JALU_AND, 4, JR_RDI, (1u << JIT_RET_CYC_SHIFT) - 1u);           /* edi = done · 종류 */
    }
    je_store_d(&e, JR_RDI, 4, JR_BASE, JIT_EXITRAW_DISP);                   /* ★조회가 스크래치를 다 쓴다 — OUT 이 여기서 되읽는다 */
    je_load_d(&e, JR_RSI, 8, JR_BASE, JIT_CUR_DISP);                        /* rsi = b (블록이 RSI 를 이탈값으로 썼다) */
    if (g_pace_on) {
        /* ★§pacer — c->cyc_left −= 출구 사이클.  OUT 으로 C 에 가는 마지막 블록도 여기서 낸다 (C 는 드라이버 판에서 다시 안 낸다).
         *   ★분기 없이 (사용자 2026-10-09: 홉마다 타는 분기는 BTB 예산이다) · 메모리 읽기 없이.  플래그는 홉에서 죽어 있다. */
        je_u8(&e, 0x4C); je_u8(&e, 0x29); je_u8(&e, 0x9D); je_u32(&e, (UINT32)offsetof(jit_cpu_t, cyc_left));   /* sub [rbp+left], r11 */
        if (g_pace_on >= 2u)
            jd_out(&e, &outs, 0x8);   /* ★§pacer — js OUT: 예산 소진 → C 의 페이서 (`jit_pace_wait`).  이탈값은 이미 적어 뒀다 */
    }
    je_loadzx16(&e, JR_R8, JR_RSI, (int)offsetof(jit_block_t, ninsn));      /* r8d = ninsn */
    /* ── ★§link-now — 미링크 엣지(이탈값 = JIT_RET(ninsn, EDGE0/1))는 «다 돈 블록» 이다: OUT 이 아니라 보통 홉으로 가고 엣지 번호만
     *    적어 둔다 (조회가 맞으면 아래 히트가 그 자리에서 링크한다).  ★평소(= ninsn)는 «안 타는» 분기로 지나간다 — 엣지 판정은
     *    바깥 자리(차가운 길)에.  홉마다 타는 분기는 큰 코드의 비용이다 (§link-queue 첫 판이 둘을 더해 Quake −3.5 %). */
    je_alu_rr(&e, JALU_CMP, 4, JR_RDI, JR_R8);
    edgechk_site = je_jcc_fwd(&e, 0x5);                                     /* jne → 바깥: 엣지인가, 아니면 OUT */
    edgechk_ret = e.len;
    /* (홉 계수 `[hop_insns] += done · [hops]++` 는 갔다 — 2026-09-21 사용자 결정: 상시 비용의 대략치 계수는
     *  없애고, 정확한 명령 수는 노브 아래 §xcount 브릿지 하나로.  C 진입 수 `g_jit_blocks_run` 만 C 에서 센다.) */
    /* ── 경계 판정 — 끊을 이유는 넷뿐이다 (사용자, 2026-09-18): 내부(bail 등 — 위) · 외부(초인종 — 아래) · 체인 불가
     *    명령(no_chain·그림자·TF) · 미스(조회).  «직선 끝» 과 «모드 더러움» 은 끊을 이유가 아니라 홉의 일이다 ── */
    jd_cmp_m8_i(&e, JR_RSI, (int)offsetof(jit_block_t, no_chain), 0);     jd_out(&e, &outs, 0x5);
    /* ── 직선 끝 (★§flat-hop: 모드 재계산 «앞» 으로 — 데이터 세그먼트 적재는 CS.D 를 안 바꾸고, far 이동은 ends_branch 라 여기를 건너뛴다): rip = b->rip + b->nbytes (CS.D 마스크 — `jit_advance_rip` 그대로: 16 비트면 상위 보존).  옛 C 루프는
     *    분기 종결자만 체인해 여기서 디스패처로 돌아갔다 (Win95 idle OUT 의 48 %) — 경계의 몫(IRQ)은 초인종이 진다. */
    jd_cmp_m8_i(&e, JR_RSI, (int)offsetof(jit_block_t, ends_branch), 0);
    { UINT32 isbr = je_jcc_fwd(&e, 0x5);
      je_load_d(&e, JR_RDI, 4, JR_RSI, (int)offsetof(jit_block_t, rip));
      je_alu_rm(&e, JALU_ADD, 4, JR_RDI, JR_RSI, (int)offsetof(jit_block_t, nbytes));    /* edi = 진입 + nbytes */
      jd_test_m8_i(&e, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode), JIT_MODE_IS32);
      { UINT32 w32 = je_jcc_fwd(&e, 0x5);
        je_store_d(&e, JR_RDI, 2, JR_BASE, (int)offsetof(jit_cpu_t, rip));            /* 16 비트: 하위 16 만 (상위 보존) */
        { UINT32 done16 = je_jmp_fwd(&e);
          je_patch_fwd(&e, w32);
          je_store_d(&e, JR_RDI, 8, JR_BASE, (int)offsetof(jit_cpu_t, rip));          /* 32 비트: 0 확장한 64 비트 전체 */
          je_patch_fwd(&e, done16); } }
      je_patch_fwd(&e, isbr); }
    mode_entry = e.len;                                                       /* ★§flat-hop — MODE 이탈(블록이 rip 을 썼다)이 여기로 합류한다 */
    /* (그림자는 여기서 나가지 않는다 — §shadow-hop: 히트한 블록이 그림자 판인지만 본다.  `mov ss` 가 FLAT 을 바꿔 §flat-guard 로
     *  나온 자리가 늘 그림자를 안고 있었다 — VCPI 전환마다 C 고리 한 바퀴 ~2 700 tsc) */
    /* ── 모드 더러움: 블록 끝의 세그먼트 적재(`b->mode_dirty`) · 겹의 far 이동(`c->jit_mode_dirty`) → 모드 워드를 «여기서»
     *    asm 으로 다시 센다 — `jit_mode_compute` 그대로 (PE·VM·CS.D·CPL3·AC·FLAT·Z0 · 창 노브면 PG).  스크래치 R9~R11 뿐, 겹 없음
     *    (사용자: 고정 루틴의 핫 루프에서 집을 내리고 C 를 부를 이유가 없다).  옛 C 홉은 여기서 나갔다 — Win95 idle OUT 의 14 %. */
    jd_cmp_m8_i(&e, JR_RSI, (int)offsetof(jit_block_t, mode_dirty), 0);
    { UINT32 dirty1 = je_jcc_fwd(&e, 0x5);
      jd_cmp_m8_i(&e, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode_dirty), 0);
      { UINT32 clean = je_jcc_fwd(&e, 0x4);
        je_patch_fwd(&e, dirty1);
        jd_emit_mode_compute(&e);
        je_patch_fwd(&e, clean); } }
    jd_test_m8_i(&e, JR_BASE, (int)offsetof(jit_cpu_t, rflags) + 1, 0x01); jd_out(&e, &outs, 0x5);   /* TF (bit 8) */
    jd_cmp_abs_i8(&e, (UINT64)(UINTN)&g_jit_exit, 0);                  jd_out(&e, &outs, 0x5);   /* 초인종 */
    jd_and_m8_i(&e, JR_BASE, (int)offsetof(jit_cpu_t, rflags) + 2, 0xFE);                        /* RF (bit 16) 지우기 */
    jd_mov_abs8_i (&e, (UINT64)(UINTN)&g_jit_fault.active, 0);
    jd_mov_abs32_i(&e, (UINT64)(UINTN)&g_jit_side_exit, 0);
    jd_mov_abs8_i (&e, (UINT64)(UINTN)&g_selfmod_hit, 0);
    jd_mov_abs8_i (&e, (UINT64)(UINTN)&g_jit_sp_undo.valid, 0);
    /* ── 조회: dc_off · CS-limit · lin ── */
    je_load_d(&e, JR_RDI, 4, JR_BASE, (int)offsetof(jit_cpu_t, rip));                 /* edi = rip (하위 32) */
    je_loadzx8(&e, JR_R9, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode));               /* r9d = 모드 워드 */
    je_test_ri(&e, 4, JR_R9, JIT_MODE_IS32);
    { UINT32 is32 = je_jcc_fwd(&e, 0x5);
      je_movx_rr(&e, JR_RDI, JR_RDI, 2u, 4u, FALSE);                                    /* 16 비트 CS: dc_off = rip & 0xFFFF */
      je_patch_fwd(&e, is32); }
    jd_mov_rr32(&e, JR_R11, JR_RDI);                                                      /* r11d = dc_off (키의 rip) */
    je_alu_rm(&e, JALU_CMP, 4, JR_RDI, JR_BASE, CS_LIMIT); jd_out(&e, &outs, 0x7);        /* ja OUT (#GP(0) 는 C) */
    je_alu_rm(&e, JALU_ADD, 4, JR_RDI, JR_BASE, CS_BASE);                                 /* edi = lin */
    /* ── 페이징: TLB 히트만 ── */
    jd_test_m8_i(&e, JR_BASE, (int)offsetof(jit_cpu_t, cr0) + 3, 0x80);                /* CR0.PG (bit 31) */
    { UINT32 nopg = je_jcc_fwd(&e, 0x4);
      tlbchk_at = e.len;                                                                  /* §link-tlbfill 가 채운 뒤 여기로 되돈다 */
      jd_mov_rr32(&e, JR_R8, JR_RDI); je_shift_ri(&e, 5, 4, JR_R8, 12);                   /* r8d = pg = lin>>12 */
      je_tlb_slot_pg(&e, JR_R10, JR_R8);                                                  /* r10 = TLB_IDX(pg) × 64 (§tlb-hash) */
      jd_add_r64_abs(&e, JR_R10, (UINT64)(UINTN)&g_tlb_base);                             /* r10 = &g_tlb[i] (§tlb-ctx — 다음이 cmp: 플래그는 죽었다) */
      jd_cmp_m8_i(&e, JR_R10, (int)offsetof(tlb_ent_t, valid), 0);    miss_site[0] = je_jcc_fwd(&e, 0x4);   /* 무효 → 채우기 */
      je_alu_rm(&e, JALU_CMP, 4, JR_R8, JR_R10, (int)offsetof(tlb_ent_t, tag)); miss_site[1] = je_jcc_fwd(&e, 0x5);   /* 다른 페이지 → 채우기 */
      /* ★§drv-4m (12-07) — 4M 항목도 그대로 잇는다: §pse-split (ba3401f4) 뒤 큰 페이지 항목은 4 KB 조각 (frame = 조각 · hostpg ·
       *   accessed = 1) 이라 아래 hostpg · accessed 검사가 4 KB 항목과 같다 (`tlb_ad_fresh` 도 large 면 TRUE).  전엔 여기서 OUT —
       *   XP 커널 (4 MB 사상) 의 블록 사이 홉이 전부 C 로 가 C 진입의 ~85 % 였다 (윈도우 XP JIT_ONLY 바쁜 클럭 ~90 MHz). */
      jd_cmp_m64_i8(&e, JR_R10, (int)offsetof(tlb_ent_t, hostpg), 0); jd_out(&e, &outs, 0x4);   /* 장치 프레임 → C */
      /* ★`tlb_ad_fresh(t, FALSE)` 그대로: A 가 기록돼 있으면 곧 신선.  아니면 PTE 를 되읽어 «present ∧ 같은 프레임»
       *   이어야 신선 — 코드 페이지는 데이터 접근이 없으면 A 가 영영 0 이라(페치 채움은 A 를 안 올린다) 여기서
       *   OUT 하면 PM 코드의 홉이 전부 C 로 간다.  되읽기 = guest_pages[pte_a>>12] + (pte_a & 0xFFF) (RAM 안일 때만;
       *   himap·미백킹은 C).  불일치의 `tlb_ent_kill` 은 C 가 한다 (OUT). */
      jd_cmp_m8_i(&e, JR_R10, (int)offsetof(tlb_ent_t, accessed), 0);
      { UINT32 fresh = je_jcc_fwd(&e, 0x5);                                                     /* jne fresh */
        /* ★스크래치: RSI·R8·R9 만 — R11 은 dc_off(키의 rip), RDI 는 lin 을 들고 있다 (첫 판이 R11 을 써서 Win95 의
         *   깨끗한 히트 97 % 가 rip 비교에서 OUT 했다).  R8(pg)은 태그 비교 뒤라 자유. */
        je_load_d(&e, JR_RSI, 4, JR_R10, (int)offsetof(tlb_ent_t, pte_a));                     /* esi = pte_a */
        jd_mov_rr32(&e, JR_R8, JR_RSI); je_shift_ri(&e, 5, 4, JR_R8, 12);                       /* r8d = pte 페이지 */
        jd_mov_r64_abs(&e, JR_R9, (UINT64)(UINTN)&g_guest_num_pages);
        je_alu_rr(&e, JALU_CMP, 8, JR_R8, JR_R9); jd_out(&e, &outs, 0x3);                       /* jae OUT (RAM 밖 — C) */
        jd_mov_r64_abs(&e, JR_R9, (UINT64)(UINTN)&guest_pages);
        jd_load_idx8_64(&e, JR_R9, JR_R9, JR_R8);                                               /* r9 = guest_pages[pg] */
        je_test_rr(&e, 8, JR_R9, JR_R9); jd_out(&e, &outs, 0x4);                                /* 미백킹 → C */
        je_alu_ri(&e, JALU_AND, 4, JR_RSI, 0xFFFu);
        jd_load_idx1_32(&e, JR_RSI, JR_R9, JR_RSI);                                             /* esi = PTE */
        je_test_ri(&e, 4, JR_RSI, 1u); jd_out(&e, &outs, 0x4);                                  /* ¬present → C */
        je_alu_ri(&e, JALU_AND, 4, JR_RSI, 0xFFFFF000u);
        je_alu_rm(&e, JALU_CMP, 4, JR_RSI, JR_R10, (int)offsetof(tlb_ent_t, frame)); jd_out(&e, &outs, 0x5);   /* 프레임 바뀜 → C */
        je_loadzx8(&e, JR_R9, JR_BASE, (int)offsetof(jit_cpu_t, jit_mode));                  /* r9d = 모드 워드 복원 */
        je_patch_fwd(&e, fresh); }
      je_alu_ri(&e, JALU_AND, 4, JR_RDI, 0xFFFu);
      je_alu_rm(&e, JALU_OR, 4, JR_RDI, JR_R10, (int)offsetof(tlb_ent_t, frame));           /* gpa = frame | off */
      je_patch_fwd(&e, nopg); }
    jd_and_r32_abs(&e, JR_RDI, (UINT64)(UINTN)&g_a20_mask);                                 /* A20 */
    /* ── 슬롯·비교 ── */
    jd_mov_rr32(&e, JR_R8, JR_RDI); je_shift_ri(&e, 5, 4, JR_R8, 13); je_alu_rr(&e, JALU_XOR, 4, JR_R8, JR_RDI);
    jd_mov_rr32(&e, JR_R10, JR_R9); je_shift_ri(&e, 4, 4, JR_R10, 7);  je_alu_rr(&e, JALU_XOR, 4, JR_R8, JR_R10);
    jd_mov_rr32(&e, JR_R10, JR_R11); je_shift_ri(&e, 4, 4, JR_R10, 5); je_alu_rr(&e, JALU_XOR, 4, JR_R8, JR_R10);   /* ^ rip<<5 — jit.c JIT_SET_IDX */
    jd_and_r32_abs(&e, JR_R8, (UINT64)(UINTN)&g_jit_set_mask);                              /* 2-way: 집합의 way0 슬롯 */
    je_u8(&e, 0x45); je_u8(&e, 0x69); je_u8(&e, 0xC0); je_u32(&e, (UINT32)sizeof(jit_block_t));   /* imul r8d, r8d, sizeof */
    jd_mov_r64_abs(&e, JR_R10, (UINT64)(UINTN)&g_jit_cache);
    jd_add_rr64(&e, JR_R8, JR_R10);                                                          /* r8 = &cache[way0] */
    /* ★2-way (jit.c `g_jit_set_mask`) — way0 가 안 맞으면 way1 (r8 += sizeof) 을 같은 비교로.  way0 히트는 옛 경로 그대로. */
    _Static_assert(sizeof(jit_block_t) <= 127u, "2-way: add r8, imm8 로 옆 칸 — jit_block_t 가 127 B 를 넘었다");
    UINT32 xmiss[5]; unsigned nx = 0;                                      /* §drv-xlate — way1 도 안 맞았다 → 그 자리에서 번역 */
    {   UINT32 miss0[5], hit0 = 0; unsigned nm = 0, q_, way;
        for (way = 0; way < 2u; way++) {
            if (way == 1u) {
                for (q_ = 0; q_ < nm; q_++) je_patch_fwd(&e, miss0[q_]);
                jd_add_r64_i8(&e, JR_R8, (UINT8)sizeof(jit_block_t));                           /* r8 = &cache[way1] */
            }
#define JD_KEY_MISS(cc) do { if (way == 0u) miss0[nm++] = je_jcc_fwd(&e, (cc)); else xmiss[nx++] = je_jcc_fwd(&e, (cc)); } while (0)
            jd_cmp_m8_i(&e, JR_R8, (int)offsetof(jit_block_t, valid), 0); JD_KEY_MISS(0x4);
            jd_mov_r32_abs(&e, JR_R10, (UINT64)(UINTN)&g_dc_gen);
            je_alu_rm(&e, JALU_CMP, 4, JR_R10, JR_R8, (int)offsetof(jit_block_t, gen));  JD_KEY_MISS(0x5);
            je_alu_rm(&e, JALU_CMP, 4, JR_RDI, JR_R8, (int)offsetof(jit_block_t, tag));  JD_KEY_MISS(0x5);
            je_alu_rm(&e, JALU_CMP, 1, JR_R9, JR_R8, (int)offsetof(jit_block_t, mode));  JD_KEY_MISS(0x5);   /* r9b (REX 有) */
            je_alu_rm(&e, JALU_CMP, 4, JR_R11, JR_R8, (int)offsetof(jit_block_t, rip));  JD_KEY_MISS(0x5);   /* 진입 rip 도 키 (DESIGN-CHAIN §2-b) */
#undef JD_KEY_MISS
            if (way == 0u) hit0 = je_jmp_fwd(&e);                                               /* way0 히트 → 비교 뒤로 */
        }
        je_patch_fwd(&e, hit0); }                                                               /* way0 히트가 여기 합류 */
    /* (§straddle-tail — 걸친 블록은 따로 보지 않는다: 꼬리는 블록이 마지막 명령 앞에서 스스로 검사한다) */
    /* (자기수정 — 스탬프 줄 루프가 없다: 코드 페이지 쓰기는 §smc-guard 핸들러가 블록을 죽인다) */
    /* ★§shadow-hop — 그림자를 안고 들어가려면 그림자 판 번역이어야 한다 (`jit_run_one` 의 §shadow-entry 판정 그대로: 아니면 C 가 다시 번역).
     *   그림자 판은 첫 명령 뒤에 정산·IRQ 창을 스스로 낸다.  홉에서 호스트 플래그는 죽어 있다. */
    {   UINT32 noshad;
        jd_cmp_m8_i(&e, JR_BASE, (int)offsetof(jit_cpu_t, int_shadow), 0); noshad = je_jcc_fwd(&e, 0x4);
        jd_cmp_m8_i(&e, JR_R8, (int)offsetof(jit_block_t, shadow_entry), 0); jd_out(&e, &outs, 0x4);
        je_patch_fwd(&e, noshad); }
    /* ── 히트: publish, 다음 홉 ── */
    hit_at = e.len;
    /* ★§link-now — 앞 블록이 미링크 엣지로 나왔으면 바깥 자리에서 곧장 링크한다 (평소는 안 타는 분기) */
    jd_cmp_abs_i8(&e, (UINT64)(UINTN)&g_jit_lq_pend, 0);
    link_site = je_jcc_fwd(&e, 0x5);                                         /* jne → 바깥: 링크 */
    link_ret = e.len;
    {   /* §page-exec (jit.c) — §smc-guard §6 이 읽는다: g_cpw_pexec[페이지] = g_cpw_epoch (걸친 꼬리 페이지도 — `cpw_note_exec` 와 같은 규칙) */
        UINT32 nost_;
        je_load_d(&e, JR_RSI, 4, JR_R8, (int)offsetof(jit_block_t, tag));                     /* esi = tag */
        je_shift_ri(&e, 5, 4, JR_RSI, 12);                                                     /* shr esi, 12 */
        jd_mov_r32_abs(&e, JR_R10, (UINT64)(UINTN)&g_cpw_epoch);                               /* r10d = 세대 */
        je_u8(&e, 0x44); je_u8(&e, 0x89); je_u8(&e, 0x14); je_u8(&e, 0xB5);                    /* mov [rsi*4 + abs32], r10d */
        je_u32(&e, (UINT32)(UINTN)g_cpw_pexec);
        je_loadzx8(&e, JR_RSI, JR_R8, (int)offsetof(jit_block_t, straddle));                   /* 홉에서 호스트 플래그는 죽어 있다 */
        je_test_rr(&e, 4, JR_RSI, JR_RSI);
        nost_ = je_jcc_fwd(&e, 0x4);                                                           /* jz — 안 걸쳤다 */
        je_load_d(&e, JR_RSI, 4, JR_R8, (int)offsetof(jit_block_t, tail_pg));                  /* esi = tail_pg */
        je_shift_ri(&e, 5, 4, JR_RSI, 12);
        je_alu_ri(&e, JALU_AND, 4, JR_RSI, 0xFFFFFu);
        je_u8(&e, 0x44); je_u8(&e, 0x89); je_u8(&e, 0x14); je_u8(&e, 0xB5);                    /* mov [rsi*4 + abs32], r10d */
        je_u32(&e, (UINT32)(UINTN)g_cpw_pexec);
        je_patch_fwd(&e, nost_);
    }
    je_store_d(&e, JR_R8, 8, JR_BASE, JIT_CUR_DISP);
    je_mov_rr64(&e, JR_RSI, JR_R8);
    jd_jmp_back(&e, loop_at);
    /* ── §link-now 바깥 ① — 이탈값 ≠ ninsn: 엣지 종류면 번호를 적고 홉으로 돌아가고, 아니면 OUT (bail · side-exit · RIPSET) ── */
    je_patch_fwd(&e, edgechk_site);
    {   /* ★§flat-hop — MODE 이탈: rip 은 블록이 썼고 모드는 더럽혀졌다 → 모드 재계산·홉으로 (OUT 아님) */
        UINT32 notmode;
        jd_mov_rr32(&e, JR_R10, JR_RDI); je_shift_ri(&e, 5, 4, JR_R10, (UINT8)JIT_RET_KIND_SHIFT);   /* 종류 (사이클 칸은 위에서 뗐다) */
        je_alu_ri(&e, JALU_CMP, 4, JR_R10, JIT_RET_KIND_MODE); notmode = je_jcc_fwd(&e, 0x5);
        jd_jmp_back(&e, mode_entry);
        je_patch_fwd(&e, notmode); }
    {   /* ★§fault-hop — 번역 코드가 무장한 폴트로 나왔다 (종류 PLAIN · done < ninsn · g_jit_fault.active): `jit_drv_fault` 가 C 디스패처와
         *   같은 정리 뒤 전달하면 rip·모드는 그쪽이 썼다 → `mode_entry` 로 홉.  못 하면(0) OUT — C 가 오늘처럼 한다.
         *   r10d = 종류 (위 MODE 판정이 남겼다).  RSP: 몸 ≡ 8 → push 하나 ≡ 0 → call. */
        UINT32 notplain, nofault;
        je_test_rr(&e, 4, JR_R10, JR_R10); notplain = je_jcc_fwd(&e, 0x5);
        je_u8(&e, 0x80); jd_abs32_modrm(&e, 7, (UINT64)(UINTN)&g_jit_fault.active); je_u8(&e, 0);   /* cmp byte [abs32], 0 */
        nofault = je_jcc_fwd(&e, 0x4);
        je_push_reg(&e, JR_RDI);
        je_flush_homes(&e);
        je_mov_rr64(&e, JR_RDI, JR_BASE);                                                 /* rdi = c */
        je_movabs(&e, JR_RAX, JIT_C_ADDR(jit_drv_fault));
        je_call_reg(&e, JR_RAX);
        je_mov_rr_w(&e, 4, JR_RSI, JR_RAX);                                               /* esi = 전달했나 */
        je_load_homes(&e);
        je_pop_reg(&e, JR_RDI);
        je_test_rr(&e, 4, JR_RSI, JR_RSI); jd_out(&e, &outs, 0x4);                        /* 못 했다 → C */
        je_load_d(&e, JR_RSI, 8, JR_BASE, JIT_CUR_DISP);                                  /* rsi = 나온 블록 (mode_entry 가 읽는다) */
        jd_jmp_back(&e, mode_entry);
        je_patch_fwd(&e, notplain); je_patch_fwd(&e, nofault); }
    {   UINT32 edge0;
        jd_mov_rr32(&e, JR_R9, JR_R8); je_alu_ri(&e, JALU_ADD, 4, JR_R9, JIT_RET(0u, JIT_RET_KIND_EDGE0));
        je_alu_rr(&e, JALU_CMP, 4, JR_RDI, JR_R9); edge0 = je_jcc_fwd(&e, 0x4);
        je_alu_ri(&e, JALU_ADD, 4, JR_R9, JIT_RET(0u, 1u));
        je_alu_rr(&e, JALU_CMP, 4, JR_RDI, JR_R9); jd_out(&e, &outs, 0x5);
        je_patch_fwd(&e, edge0);
        jd_mov_rr32(&e, JR_R10, JR_RDI); je_shift_ri(&e, 5, 4, JR_R10, (UINT8)JIT_RET_KIND_SHIFT);
        je_alu_ri(&e, JALU_SUB, 4, JR_R10, JIT_RET_KIND_EDGE0 - 1u);       /* 1 + 엣지 번호 */
        jd_mov_abs_r64(&e, (UINT64)(UINTN)&g_jit_lq_pend, JR_R10);
        jd_jmp_back(&e, edgechk_ret); }
    /* ── §link-now 바깥 ② — 조회가 맞았다: 앞 블록 = [cur] · 목표 = r8 → `jit_drv_link_now` (TLB 채우기와 같은 규약: 집을 내리고
     *    부른 뒤 올린다 · RSP 정렬은 push 셋).  링크 판정·패치는 `jit_block_link_edge` 한 곳 — 드라이버는 «부르기» 만. ── */
    je_patch_fwd(&e, link_site);
    {   /* ★§gl — 대기 값이 칸(주소 ≥ 3)이면 그 칸을 «지금 찾은 블록» 으로 채운다 (asm — C 호출 없음).  r8 = 슬롯 · edi = gpa ·
         *   r9 = 모드 · r11 = dc_off.  걸친 블록·TLB 읽기 태그가 안 선 페이지·A20 이 프레임을 바꾸는 사상은 칸을 비운다 (다음에도 드라이버). */
        const int CS_BASE_ = (int)offsetof(jit_cpu_t, seg) + VM_SEG_CS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base);
        UINT32 cpath, bad[3], pg0, done1, done2; unsigned nb = 0, q;
        jd_mov_r64_abs(&e, JR_RSI, (UINT64)(UINTN)&g_jit_lq_pend);
        je_alu_ri(&e, JALU_CMP, 8, JR_RSI, 3u); cpath = je_jcc_fwd(&e, 0x2);                   /* jb — 엣지 번호 → C 링크 */
        jd_mov_abs32_i(&e, (UINT64)(UINTN)&g_jit_lq_pend, 0);                                  /* 칸 주소 < 4 GB — 하위만 지워도 0 */
        je_u8(&e, 0x48); je_u8(&e, 0xFF); jd_abs32_modrm(&e, 0, (UINT64)(UINTN)&g_gl_fills);   /* inc qword [abs32] */
        jd_cmp_m8_i(&e, JR_R8, (int)offsetof(jit_block_t, straddle), 0);  bad[nb++] = je_jcc_fwd(&e, 0x5);
        je_store_d(&e, JR_R9, 1, JR_RSI, GLC_MODE);                                             /* §gl-fast — 모드 · fn · 죽음 세대 */
        je_load_d(&e, JR_R10, 8, JR_R8, (int)offsetof(jit_block_t, fn)); je_store_d(&e, JR_R10, 8, JR_RSI, GLC_FN);
        jd_mov_r32_abs(&e, JR_R10, (UINT64)(UINTN)&g_blk_kill_ep); je_store_d(&e, JR_R10, 4, JR_RSI, GLC_KEP);
        je_store_d(&e, JR_R11, 4, JR_RSI, GLC_RIP);
        je_store_d(&e, JR_R8, 4, JR_RSI, GLC_SLOT);
        je_store_d(&e, JR_RDI, 4, JR_RSI, GLC_GPA);
        jd_mov_rr32(&e, JR_R10, JR_RDI); je_shift_ri(&e, 5, 4, JR_R10, 12); je_shift_ri(&e, 4, 4, JR_R10, 2);
        je_alu_ri(&e, JALU_ADD, 4, JR_R10, (UINT32)(UINTN)g_cpw_pexec);                        /* &g_cpw_pexec[gpa >> 12] */
        je_store_d(&e, JR_R10, 4, JR_RSI, GLC_PEX);
        je_load_d(&e, JR_R10, 4, JR_BASE, CS_BASE_);
        je_store_d(&e, JR_R10, 4, JR_RSI, GLC_BASE);
        je_test_ri(&e, 4, JR_R9, JIT_MODE_PG); pg0 = je_jcc_fwd(&e, 0x4);
        je_alu_rr(&e, JALU_ADD, 4, JR_R10, JR_R11); je_alu_ri(&e, JALU_AND, 4, JR_R10, 0xFFFFF000u);   /* r10 = 선형 페이지 */
        jd_mov_rr32(&e, JR_RDI, JR_R10); je_shift_ri(&e, 5, 4, JR_RDI, 12);
        je_tlb_slot_pg(&e, JR_R9, JR_RDI);
        jd_add_r64_abs(&e, JR_R9, (UINT64)(UINTN)&g_tlb_base);                                  /* r9 = &g_tlb[i] (§tlb-ctx — 다음이 cmp) */
        je_alu_rm(&e, JALU_CMP, 4, JR_R10, JR_R9, (int)offsetof(tlb_ent_t, tag_rs)); bad[nb++] = je_jcc_fwd(&e, 0x5);
        je_store_d(&e, JR_R9, 4, JR_RSI, GLC_TLB);
        jd_mov_r32_abs(&e, JR_R10, (UINT64)(UINTN)&g_tlb_base); je_store_d(&e, JR_R10, 4, JR_RSI, GLC_TSB);   /* §tlb-ctx — 그 항목의 벌 */
        je_load_d(&e, JR_R10, 4, JR_R9, (int)offsetof(tlb_ent_t, frame));
        je_store_d(&e, JR_R10, 4, JR_RSI, GLC_FRAME);
        jd_and_r32_abs(&e, JR_R10, (UINT64)(UINTN)&g_a20_mask);
        je_alu_rm(&e, JALU_CMP, 4, JR_R10, JR_R9, (int)offsetof(tlb_ent_t, frame)); bad[nb++] = je_jcc_fwd(&e, 0x5);
        done1 = je_jmp_fwd(&e);
        je_patch_fwd(&e, pg0);
        jd_mov_r32_abs(&e, JR_R10, (UINT64)(UINTN)&g_a20_mask);
        je_store_d(&e, JR_R10, 4, JR_RSI, GLC_A20);
        done2 = je_jmp_fwd(&e);
        for (q = 0; q < nb; q++) je_patch_fwd(&e, bad[q]);                                      /* 비운다 — 포인터는 더미로 */
        je_u8(&e, 0xC7); je_modrm_d(&e, 0, JR_RSI, GLC_RIP);  je_u32(&e, 0xFFFFFFFFu);
        je_u8(&e, 0xC7); je_modrm_d(&e, 0, JR_RSI, GLC_TLB);  je_u32(&e, (UINT32)(UINTN)&g_gl_dummy_tlb);
        je_u8(&e, 0xC7); je_modrm_d(&e, 0, JR_RSI, GLC_SLOT); je_u32(&e, (UINT32)(UINTN)&g_gl_dummy_blk);
        je_patch_fwd(&e, done1); je_patch_fwd(&e, done2);
        jd_jmp_back(&e, link_ret);
        je_patch_fwd(&e, cpath); }
    je_push_reg(&e, JR_R8); je_push_reg(&e, JR_R9); je_push_reg(&e, JR_R11);
    je_flush_homes(&e);
    je_load_d(&e, JR_RDI, 8, JR_BASE, JIT_CUR_DISP);                         /* rdi = 앞 블록 */
    je_mov_rr64(&e, JR_RSI, JR_R8);                                          /* rsi = 목표 */
    je_movabs(&e, JR_RAX, JIT_C_ADDR(jit_drv_link_now));
    je_call_reg(&e, JR_RAX);
    je_load_homes(&e);
    je_pop_reg(&e, JR_R11); je_pop_reg(&e, JR_R9); je_pop_reg(&e, JR_R8);
    jd_jmp_back(&e, link_ret);
    /* ── ★§link-tlbfill — TLB 미스: 조회 레지스터(lin·모드·dc_off)를 보존하고 집을 내린 채 `jit_drv_tlb_fill` → 되돌기.
     *   RSP: 드라이버 몸 ≡ 8 → push 셋 ≡ 0 → call (정렬).  홉에서 호스트 플래그는 죽어 있다. ── */
    je_patch_fwd(&e, miss_site[0]); je_patch_fwd(&e, miss_site[1]);
    je_push_reg(&e, JR_RDI); je_push_reg(&e, JR_R9); je_push_reg(&e, JR_R11);
    je_flush_homes(&e);
    je_mov_rr64(&e, JR_RSI, JR_RDI);                                                      /* esi = lin */
    je_mov_rr64(&e, JR_RDI, JR_BASE);                                                     /* rdi = c */
    je_movabs(&e, JR_RAX, JIT_C_ADDR(jit_drv_tlb_fill));
    je_call_reg(&e, JR_RAX);
    je_mov_rr_w(&e, 4, JR_RSI, JR_RAX);                                                   /* esi = 채웠나 */
    je_load_homes(&e);
    je_pop_reg(&e, JR_R11); je_pop_reg(&e, JR_R9); je_pop_reg(&e, JR_RDI);
    je_test_rr(&e, 4, JR_RSI, JR_RSI); jd_out(&e, &outs, 0x4);                            /* 못 채웠다(폴트 등) → C */
    jd_jmp_back(&e, tlbchk_at);
    /* ── ★§drv-xlate — 조회 미스: 조회 레지스터(gpa·모드·dc_off)를 보존하고 집을 내린 채 `jit_drv_translate` → 새 블록이면 히트 자리로
     *   (r8 = 블록 — §link-now 대기 엣지도 거기서 링크된다) · 0 이면 OUT.  RSP: 드라이버 몸 ≡ 8 → push 셋 ≡ 0 → call (정렬).
     *   홉에서 호스트 플래그는 죽어 있다 (블록을 부르기 직전에 올린다).  ★결과는 R8 로 — 집 올리기가 RAX 를 덮는다. ── */
    for (unsigned q = 0; q < nx; q++) je_patch_fwd(&e, xmiss[q]);
    je_push_reg(&e, JR_RDI); je_push_reg(&e, JR_R9); je_push_reg(&e, JR_R11);
    je_flush_homes(&e);
    je_mov_rr64(&e, JR_RSI, JR_RDI);                                                      /* esi = gpa */
    jd_mov_rr32(&e, JR_RDX, JR_R11);                                                      /* edx = dc_off */
    je_mov_rr64(&e, JR_RDI, JR_BASE);                                                     /* rdi = c */
    je_movabs(&e, JR_RAX, JIT_C_ADDR(jit_drv_translate));
    je_call_reg(&e, JR_RAX);
    je_mov_rr64(&e, JR_R8, JR_RAX);                                                       /* r8 = 새 블록 | 0 */
    je_load_homes(&e);
    je_pop_reg(&e, JR_R11); je_pop_reg(&e, JR_R9); je_pop_reg(&e, JR_RDI);
    je_test_rr(&e, 8, JR_R8, JR_R8); jd_out(&e, &outs, 0x4);                              /* 못 세웠다 → C */
    jd_jmp_back(&e, hit_at);
    /* ── OUT: 집 여덟 → 파일, 이탈값 → EAX, 프레임 되감기 ── */
    {   UINT32 stub_at[JD_OUT_MAX], out_at;
        for (unsigned i = 0; i < outs.n; i++) {                          /* 자리마다 스텁 → 공통 OUT */
            je_patch_fwd(&e, outs.at[i]);
            jd_mov_abs8_i(&e, (UINT64)(UINTN)&g_jit_drv_out_site, (UINT8)i);
            stub_at[i] = je_jmp_fwd(&e);
        }
        out_at = e.len;
        for (unsigned i = 0; i < outs.n; i++) {                          /* 스텁의 jmp → 여기 */
            UINT32 rel = out_at - (stub_at[i] + 4u);
            e.buf[stub_at[i]] = (UINT8)rel; e.buf[stub_at[i] + 1] = (UINT8)(rel >> 8);
            e.buf[stub_at[i] + 2] = (UINT8)(rel >> 16); e.buf[stub_at[i] + 3] = (UINT8)(rel >> 24);
        } }
    je_flush_homes(&e);
    je_load_d(&e, JR_RAX, 4, JR_BASE, JIT_EXITRAW_DISP);                    /* eax = 나온 블록의 이탈값 */
    je_pop_reg(&e, JR_R15); je_pop_reg(&e, JR_R14); je_pop_reg(&e, JR_R13); je_pop_reg(&e, JR_R12);   /* 복원 */
    je_pop_reg(&e, JR_RBP); je_pop_reg(&e, JR_RBX);                                                     /* 〃 */
    je_u8(&e, 0xC3);
    /* ★§ras — GLCHK_RAS: 꼭대기를 꺼내 (바이트 −1 · 감김) 0 이 아니면 RDI (칸) 를 그것으로 바꾸고 GLCHK 로 떨어진다.  R9·R10 스크래치,
     *   플래그는 GLCHK 가 어차피 다시 올린다 (출구 자리에서 호스트 플래그는 죽어 있다). */
    g_jit_glchk_ras = (UINT64)(UINTN)(g_jit_driver_page + e.len);
    {   const UINT32 top = (UINT32)(UINTN)&g_ras_top, tab = (UINT32)(UINTN)g_ras;
        je_u8(&e, 0x44); je_u8(&e, 0x0F); je_u8(&e, 0xB6); je_u8(&e, 0x0C); je_u8(&e, 0x25); je_u32(&e, top);   /* movzx r9d, byte [top] */
        je_u8(&e, 0x46); je_u8(&e, 0x8B); je_u8(&e, 0x14); je_u8(&e, 0x8D); je_u32(&e, tab);                   /* mov r10d, [r9*4 + tab] */
        je_u8(&e, 0x45); je_u8(&e, 0x8D); je_u8(&e, 0x49); je_u8(&e, 0xFF);                                     /* lea r9d, [r9 − 1] */
        je_u8(&e, 0x44); je_u8(&e, 0x88); je_u8(&e, 0x0C); je_u8(&e, 0x25); je_u32(&e, top);                    /* mov [top], r9b */
        je_u8(&e, 0x45); je_u8(&e, 0x85); je_u8(&e, 0xD2);                                                      /* test r10d, r10d */
        je_u8(&e, 0x41); je_u8(&e, 0x0F); je_u8(&e, 0x45); je_u8(&e, 0xFA); }                                   /* cmovnz edi, r10d */
    g_jit_glchk = (UINT64)(UINTN)(g_jit_driver_page + e.len);              /* ★§gl — 출구가 `call [abs32]` 로 부르는 루틴 */
    jd_emit_glchk(&e);
    if (e.overflow) jit_strict_die("드라이버", "페이지가 찼다");
    g_jit_driver_len = e.len;
    g_jit_driver = (jit_driver_fn)(void *)g_jit_driver_page;
}

/* 드라이버 축이 «열려» 있나 — 디버그 축 하나라도 서 있으면 오늘의 C 홉 (DESIGN-CHAIN §7: markverify · bisect · budget ·
 * jprof · `JIT_NOTLB` 는 강제 0).  `JIT_LINK=0` 이 대조군. */
static void jit_link_axis_init(void)
{
    const char *k = getenv("JIT_LINK");
    BOOLEAN want = !(k && *k == '0');
    { const char *ke = getenv("JIT_EDGE"); g_jit_edge_on = !(ke && *ke == '0'); }   /* 직접 엣지 축 (드라이버 축 안에서만 뜻이 있다) */
    { const char *ka = getenv("JIT_LINK_AUDIT"); g_jit_link_audit = (ka && *ka && *ka != '0');
      if (g_jit_link_audit) serial_print("[jit] §link-audit ON — C 홉마다 «나온 블록» 의 링크 부기 검사 + 블록 머리의 진입 자검(rip·모드)\n"); }
    const char *notlb = getenv("JIT_NOTLB");
    const char *why = (const char *)0;
    if (!want)                                    why = "JIT_LINK=0";
    else if (!g_jit_abs32_ok)                     why = "abs32 닿지 않음";
    else if (notlb && *notlb && *notlb != '0')    why = "JIT_NOTLB";
    g_jit_link_on = (why == (const char *)0);
    if (g_jit_link_on) { jit_build_driver();
        serial_printf("[jit] §link: 네이티브 드라이버 ON (%u B) — 홉이 C 로 안 돌아온다 (JIT_LINK=0 이 대조군)\n",
                      (unsigned)g_jit_driver_len);
        /* JIT_DRV_DUMP=<파일> — 드라이버 바이트를 파일로 (perf cycles:G 표본을 objdump 로 풀 때 · bench-results/20261021-r0perf) */
        {   const char *kd = getenv("JIT_DRV_DUMP");
            if (kd && *kd) { FILE *f = fopen(kd, "wb");
                if (f) { fwrite(g_jit_driver_page, 1, g_jit_driver_len, f); fclose(f); }
                serial_printf("[jit] §link 드라이버 덤프 %s · 페이지 %p · glchk_ras +%x · glchk +%x\n", kd, (void *)g_jit_driver_page,
                              (unsigned)(g_jit_glchk_ras - (UINT64)(UINTN)g_jit_driver_page), (unsigned)(g_jit_glchk - (UINT64)(UINTN)g_jit_driver_page)); } }
        /* ★§gl — 칸 출구.  PG 판정을 모드 워드에서 읽으므로 창 판(모드에 PG)에서만 연다 */
        {   const char *kg = getenv("JIT_GL");
            const char *gwhy = (kg && *kg == '0') ? "JIT_GL=0" : !g_win_on ? "창 판 아님 (모드 워드에 PG 가 없다)" : (const char *)0;
            if (!gwhy) {
                UINTN bytes = (UINTN)GL_POOL_N * sizeof(jit_gl_cell_t);
                g_gl_cells = (jit_gl_cell_t *)(UINTN)pmm_alloc_pages_low((bytes + 4095u) / 4096u);
                if (!g_gl_cells) gwhy = "칸 표(아래 2 GB)를 못 얻었다";
            }
            g_gl_dummy_tlb.tag_rs = g_gl_dummy_tlb.tag_ru = g_gl_dummy_tlb.tag_ws = g_gl_dummy_tlb.tag_wu = TLB_TAG_NONE;
            g_jit_gl_on = (BOOLEAN)(gwhy == (const char *)0);
            if (g_jit_gl_on) serial_print("[jit] §gl: 칸 출구 ON — 간접·far·다른 페이지 출구가 직전 목적지로 뛴다 (JIT_GL=0 이 대조군)\n");
            else serial_printf("[jit] §gl: 칸 출구 OFF (%s)\n", gwhy); } }
    if (!g_jit_link_on || !g_jit_gl_on) g_ras_on = FALSE;                  /* ★§ras — 칸 출구 위에서만 */
    if (g_ras_on) serial_print("[jit] §ras: 복귀 칸 스택 ON — near CALL 이 복귀 칸을 밀고 near RET 이 꺼내 GLCHK (JIT_RAS=0 이 대조군)\n");
    else serial_printf("[jit] §link: 드라이버 OFF (%s) — 오늘의 C 홉\n", why);
}
