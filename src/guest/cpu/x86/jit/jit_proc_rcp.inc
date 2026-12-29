/* ══ proc 굽기 · 고정 스텁 굽기의 메모리 접근 레시피 (C) ══════════════════════════════════════════════════════════════
 * dslc 쪽 소관이다 — proc 몸의 접근 구멍 (`jit_proc_acc` · `jit_proc_stk` · `jit_proc_mat_end` → `jit_link_access` · `jit_emit_stk_acc`)
 *   을 채우고, 시작 때 굽는 고정 스텁 (장치 판정 · 꼬리 스텐실) 이 같은 조각을 쓴다.  ★jem 을 부르지 않는다 — jem 은 블록 번역의
 *   방출 함수이고 (DESIGN-JIT-EMIT-C §2 · 33 행 «레시피는 dslc 쪽 개념»), 블록 자리는 jit.c 의 jem 글루가 따로 낸다.
 *   문맥은 proc 뿐이다: k = 런타임 표지 · §opproc (EA 가 이미 RSI · 미룬 착지 · 갈라 낸 느린 몫).  블록 전용 갈래 (§stub2 자리) 는 없다. */
/* §opproc ④⑥ — 창 꼴 재료 쓰기를 «빠른 길» 과 «느린 몫» 으로 가른다 (plan 레인 proc 판 굽기만): 빠른 길 = 앞 구멍 + gs 재료로 끝나고
 *   (`jmp done` 없음), 느린 몫(착지 팔 · 재료 사본 · 커밋)은 proc 의 `ret` 뒤에 낸다 — 끝에서 그대로 [SMC 검사 → 꼬리] 로 흐른다. */
#define JIT_RO_NODONE 0xFFFFFFFFu
static struct { BOOLEAN on, split; jea_t J; UINT32 k; UINT8 memf, fl2; BOOLEAN defer, reload; jlink_material_t m; } g_pmat;
static int jpr_ea_segtrans(jit_emit_t *e, const jea_t *j, UINT8 dst, UINT8 scr, BOOLEAN is_write, UINT8 xmode, UINT32 *sites, int *nsites);
static void jpr_ea_add(jit_emit_t *e, UINT8 dst, UINT8 add, UINT8 a32);
static void jpr_ac_gate(jit_emit_t *e, UINT8 w, UINT32 *sites, int *nsites);
static int jpr_ea_head(jit_emit_t *e, const jea_t *j, BOOLEAN is_write, UINT32 *sites, int *nsites);
static UINT32 jpr_tail_a(jit_emit_t *e, UINT8 w, BOOLEAN wr, BOOLEAN cpl3, UINT32 *xslow, int *nxslow);
static void jpr_pk(jit_emit_t *e, UINT32 pk);
static void jpr_slow_if_rcx(jit_emit_t *e, UINT32 *ex, int *nex);
static void jpr_hi32(jit_emit_t *e, UINT8 r);
static UINT32 jpr_tail_b(jit_emit_t *e, UINT8 w, BOOLEAN wr, BOOLEAN cpl3, UINT32 *xs, int *nxs);
static UINT32 jpr_dev_tag_check(jit_emit_t *e, UINT8 w, BOOLEAN wr);
static void jpr_dev_tag_check_nf(jit_emit_t *e, UINT8 w, BOOLEAN wr, UINT32 *miss_tag, UINT32 *miss_gen);
static void jpr_dev_proc_call(jit_emit_t *e, const jea_t *J, UINT32 k, BOOLEAN wr, BOOLEAN flags_live, UINT8 memf);
static void jpr_dev_direct_get(jit_emit_t *e, const jea_t *J, BOOLEAN wr, UINT8 memf);
static void jpr_slow(jit_emit_t *e, UINT8 memf, const jea_t *J, UINT32 k, BOOLEAN flags_live);
static void jpr_seg_gate_base(jit_emit_t *e, UINT8 seg, UINT8 w, BOOLEAN is_write);
static void jpr_seg_gate_z0(jit_emit_t *e, UINT8 seg, UINT8 w, BOOLEAN is_write);
static void jpr_seg_gate_zd(jit_emit_t *e, UINT8 seg, UINT8 w, BOOLEAN is_write);
static int jpr_ea_head_b(jit_emit_t *e, const jea_t *j, BOOLEAN is_write, UINT32 *xs, int *nxs, BOOLEAN from_file);
static BOOLEAN g_jpr_win;   /* §zdw — 다음 jpr_ea_head_b 의 자리가 창 꼬리다 (부른 쪽이 세우고 지운다) */
static BOOLEAN jpr_front_j_b(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf);
static BOOLEAN jpr_land_flush(jit_emit_t *e);
static BOOLEAN jpr_land_now(jit_emit_t *e);
static BOOLEAN jpr_front_open_b(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf);
static BOOLEAN jpr_front_j(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf);
static BOOLEAN jpr_read_mat(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf, const jlink_material_t *m, UINT8 wfa, UINT8 wfl);
static BOOLEAN jpr_write_mat(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf, const jlink_material_t *m, UINT8 wfa, UINT8 wfl, BOOLEAN defer, BOOLEAN reload);
static BOOLEAN jpr_front_open(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf);
static void jpr_join(jit_emit_t *e);
static BOOLEAN jpr_mid(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 memf);
static BOOLEAN jpr_end(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, BOOLEAN defer, UINT8 memf);

/* ── ②③ 세그먼트 변환 — 한계 게이트 + `+ seg.base` ─────────────────────────
 *
 * ★들어올 때 `dst` 는 **오프셋**이고 나갈 때 **선형 주소**다.  그 사이가 세그먼트의
 *   몫이고, ① EA 산술의 몫이 아니다.
 * ★축은 seg · wr · gate 다 — ① 의 넷과 **독립**이라 모양 열거도 따로 한다 (아래).
 * ★한계 비교는 `+ seg.base` **직전**에서만 할 수 있다 — 그 자리가 이 둘의 이음매다. */
static int jpr_ea_segtrans(jit_emit_t *e, const jea_t *j, UINT8 dst, UINT8 scr,
                                     BOOLEAN is_write, UINT8 xmode,
                                     UINT32 *sites, int *nsites)
{
    UINT8 w = j->w;
    int segb = (int)offsetof(jit_cpu_t, seg) + (int)j->seg * (int)sizeof(vm_seg_t)
             + (int)offsetof(vm_seg_t, base);
    /* ★§flat-axis (jit_engine.h JIT_MODE_FLAT) — FLAT 블록의 ES/SS/DS 는 게이트도 `+ base` 도 없다: dst 가 곧 선형
     *   주소다.  (호출처 `jpr_ea_head` 는
     *   같은 판정으로 먼저 빠진다.  모양 열거는 이 비트를 안 싣는다.) */
    if (JIT_IS_FLAT(xmode) && (j->seg == VM_SEG_ES || j->seg == VM_SEG_SS || j->seg == VM_SEG_DS))
        return 0;

    /* ══ §seg-gate — PROTECTED MODE 에서 세그먼트 검사를 인라인한다 ══════════
     * 이 자리 전까지 dst 는 **오프셋**이다(세그먼트 base 를 더하기 직전).  그래서
     * 한계 비교를 할 수 있는 유일한 지점이다.
     *
     * ★왜 필요한가: 한계/타입/usable 검사가 이 게이트 밖에서는 slow 블록의
     * lmem_get/lmem_put(seg_limit_vec) 안에만 있다 — 게이트가 없으면 비-flat 세그먼트에
     * 인라인 경로가 **검사 없이** 접근한다 (tcpusegp: 실리콘은 #GP(0)).
     *
     * ★게이트는 폴트를 «구현하지» 않는다 — 조건이 안 맞으면 slow 로 보내고, 거기
     * lmem_get/put 이 이미 완전한 검사와 in-jit 폴트 전달을 한다.  §store-native
     * 가 쓴 그 방식이다("그 일이 필요한 경우를 전부 slow 로 보낸다").
     *
     * ★real(PE=0) 은 아래 else 팔 — 캐시된 한계만 본다 (언리얼은 한계가 4G−1 이라 통과).
     * ★**V86 은 PE 게이트를 켠다** — V86 한계는 0xFFFF 로 고정이라(우리도
     * load_seg_realmode 에서 강제한다) 넘는 접근은 #GP(0) 이고, Bochs
     * write_virtual_checks 도 v8086 을 예외로 두지 않는다.  PE 비트는 **블록 키
     * (dc_mode)의 일부**라 번역 시점에 확정돼 있다 — 한 블록은 한 모드에서만 돈다.
     *
     * 조건은 seg_limit_vec 을 한 줄씩 옮긴 것이고, 보수적으로 좁혔다:
     *   · usable(P) + 평범한 expand-up 데이터만 인라인 — (ar & 0x9C) == 0x90
     *     (0x80=P, 0x10=S, 0x08=code, 0x04=E).  읽기 가능한 코드 세그먼트와
     *     expand-down 은 드무니 전부 slow.
     *   · 쓰기는 W 까지 — (ar & 0x9E) == 0x92
     *   · 한계는 off + (w-1) <= limit.  32비트 덧셈의 자리올림도 본다 —
     *     seg_limit_vec 은 64비트로 더하므로 그 폭 차이를 CF 로 메운다. */
    if (nsites && (xmode & 2u)) {                 /* PE — V86 포함 */
        int sege = (int)offsetof(jit_cpu_t, seg) + (int)j->seg * (int)sizeof(vm_seg_t);
        UINT32 notup, done_up;
        je_loadzx16(e, scr, JR_BASE, sege + (int)offsetof(vm_seg_t, attrib));
        je_alu_ri(e, JALU_AND, 4, scr, is_write ? 0x9Eu : 0x9Cu);
        je_alu_ri(e, JALU_CMP, 4, scr, is_write ? 0x92u : 0x90u);
        notup = je_jcc_fwd(e, 0x5);                                 /* JNE  → expand-down 팔 (아래) */
        je_mov_rr32(e, scr, dst);                                   /* scr = offset */
        if (w > 1) {
            je_alu_ri(e, JALU_ADD, 4, scr, (UINT32)(w - 1u));
            /* 자리올림 검사는 **addr32 에서만** 필요하다.  addr16 은 위에서 오프셋을
             * 0xFFFF 로 마스킹했으므로 off + 3 이 32비트를 넘을 수 없다 — 16비트
             * 주소 축(Win3.1/Win16 PM)에서 분기 하나가 통째로 빠진다. */
            if (j->a32) sites[(*nsites)++] = je_jcc_fwd(e, 0x2);    /* JC   → slow */
        }
        je_alu_rm(e, JALU_CMP, 4, scr, JR_BASE, sege + (int)offsetof(vm_seg_t, limit));
        sites[(*nsites)++] = je_jcc_fwd(e, 0x7);                    /* JA   → slow */
        done_up = je_jmp_fwd(e);
        /* ══ ★expand-down 팔 (2026-09-17) — 「드무니 전부 slow」 는 Win95 에서 거꾸로였다:
         *   ring-3 데이터 셀렉터(ar=0xF7)가 SS·DS 에 실려 데스크톱 국면 접근의 절반 이상이
         *   느린 길로 갔다 (S1b 실측, docs/cpu/dsl/DESIGN-CHAIN.md §7-b).
         * 규칙은 `seg_access_vec`(handlers.c §③)을 한 줄씩 옮긴 것이다:
         *   폴트 ⇔ off ≤ limit ∨ off > upper ∨ (upper − off) < w−1,  upper = D ? 4G−1 : 0xFFFF.
         * 여기서는 «통과» 조건만 인라인이고 나머지는 전부 slow (폴트는 거기서):
         *   ① ar & MASK == PLAIN|E  (P·S·데이터·expand-down·[W]) — 아니면 slow
         *   ② off > limit  (unsigned)  — 아니면 slow
         *   ③ off + (w−1) 이 안 넘친다 — a32 에서만 자리올림 검사 (addr16 은 못 넘친다)
         *   ④ D=1 이면 끝 (upper = 4G−1 ⇒ ③ 이 곧 상한) · D=0 이면 off + (w−1) ≤ 0xFFFF
         * ★`w−1` 이 두 자리에 쓰인다 — 그래서 w 가 seg 모양의 «축» 이다 (아래 gc). */
        je_patch_fwd(e, notup);
        {   /* ★실패 분기는 지역 라벨 L 하나로 모아 slow 자리 «하나» 로 낸다 — 자리가 `EA_ST_SITES`
             *   (4)에 들어야 한다.  느린 길에 jmp 하나가 더 붙을 뿐이다. */
            UINT32 lf[4]; int nlf = 0;
            je_alu_ri(e, JALU_CMP, 4, scr, is_write ? 0x96u : 0x94u);
            lf[nlf++] = je_jcc_fwd(e, 0x5);                         /* JNE  → L (코드·시스템·NP) */
            je_alu_rm(e, JALU_CMP, 4, dst, JR_BASE, sege + (int)offsetof(vm_seg_t, limit));
            lf[nlf++] = je_jcc_fwd(e, 0x6);                         /* JBE  → L (off ≤ limit) */
            if (w > 1) {
                je_mov_rr32(e, scr, dst);
                je_alu_ri(e, JALU_ADD, 4, scr, (UINT32)(w - 1u));
                if (j->a32) lf[nlf++] = je_jcc_fwd(e, 0x2);         /* JC   → L (4G 를 넘는다) */
            }
            if (w > 1 || j->a32) {
                UINT32 d1;
                je_u8(e, 0x66); je_u8(e, 0xF7);
                je_modrm_d(e, 0, JR_BASE, sege + (int)offsetof(vm_seg_t, attrib));
                je_u16(e, (UINT16)VM_SEG_ATTR_DB);                  /* test word [attrib], D/B */
                d1 = je_jcc_fwd(e, 0x5);                            /* JNE  → D=1: upper 4G−1, 끝 */
                je_alu_ri(e, JALU_CMP, 4, (w > 1) ? scr : dst, 0xFFFFu);
                lf[nlf++] = je_jcc_fwd(e, 0x7);                     /* JA   → L (off+w−1 > 0xFFFF) */
                je_patch_fwd(e, d1);
            }
            {   UINT32 ok = je_jmp_fwd(e);                          /* 통과 → DONE */
                for (int q = 0; q < nlf; q++) je_patch_fwd(e, lf[q]);   /* L: */
                sites[(*nsites)++] = je_jmp_fwd(e);                 /* JMP  → slow (자리 하나) */
                je_patch_fwd(e, ok);
            }
        }
        je_patch_fwd(e, done_up);
    } else if (nsites) {
        /* §seg-real — 리얼은 캐시된 한계와 방향만 (타입·P 를 안 본다): expand-up 데이터·코드는 off + (w−1) ≤ limit,
         *   캐시된 expand-down 데이터는 드물어 느린 길로 (정본이 방향대로 본다).  언리얼은 한계가 4G−1 이라 통과. */
        int sege = (int)offsetof(jit_cpu_t, seg) + (int)j->seg * (int)sizeof(vm_seg_t);
        je_loadzx16(e, scr, JR_BASE, sege + (int)offsetof(vm_seg_t, attrib));
        je_alu_ri(e, JALU_AND, 4, scr, 0x1Cu);
        je_alu_ri(e, JALU_CMP, 4, scr, 0x14u);
        sites[(*nsites)++] = je_jcc_fwd(e, 0x4);                    /* JE   → slow (expand-down) */
        je_mov_rr32(e, scr, dst);
        if (w > 1) {
            je_alu_ri(e, JALU_ADD, 4, scr, (UINT32)(w - 1u));
            if (j->a32) sites[(*nsites)++] = je_jcc_fwd(e, 0x2);    /* JC   → slow */
        }
        je_alu_rm(e, JALU_CMP, 4, scr, JR_BASE, sege + (int)offsetof(vm_seg_t, limit));
        sites[(*nsites)++] = je_jcc_fwd(e, 0x7);                    /* JA   → slow */
    }

    je_load_d(e, scr, 4, JR_BASE, segb);
    je_alu_rr(e, JALU_ADD, 4, dst, scr);             /* RDX = lin */
    return 0;
}
/* ★«값에 달린 주소» 의 덧셈 (§②③) — `dst += add` (+ 16 비트면 하위 16 만).  ★플래그를 안 건드린다:
 *   `lea` · `movzx` 라서 앞 명령이 호스트에 살려 둔 게스트 플래그를 이 자리가 깨지 않는다 (옛 `add`·`and` 는 깼다).
 *   EA 머리가 이 한 벌을 부른다. */
static void jpr_ea_add(jit_emit_t *e, UINT8 dst, UINT8 add, UINT8 a32)
{
    UINT8 b = dst, x = add;
    if (x == JR_RSP) { b = add; x = dst; }                                                     /* SIB 의 index 에 RSP 는 못 온다 */
    je_rex_x(e, 4u, dst, x, b); je_u8(e, 0x8D); je_mem(e, dst, b, x, 0u, 0, 0);               /* lea dst32, [dst + add] */
    if (!a32) je_movx_rr(e, dst, dst, 2u, 4u, FALSE);                                         /* movzx dst32, dst16 */
}
static void jpr_ac_gate(jit_emit_t *e, UINT8 w, UINT32 *sites, int *nsites)
{
    if (!JIT_HAS_AC(g_xlate_mode) || w < 2u) return;
    je_test_ri(e, 4, JR_RSI, (UINT32)(w - 1u));
    sites[(*nsites)++] = je_jcc_fwd(e, 0x5);                    /* JNZ → slow (#AC 는 느린 길이 낸다) */
}
static int jpr_ea_head(jit_emit_t *e, const jea_t *j, BOOLEAN is_write,
                                UINT32 *sites, int *nsites)
{
    UINT8 hb = (j->base  != 0xFFu && j->base  < 8u) ? g_jit_reg_home[j->base]  : JR_NONE;
    UINT8 hi = (j->index != 0xFFu && j->index < 8u) ? g_jit_reg_home[j->index] : JR_NONE;
    if ((j->base != 0xFFu && hb == JR_NONE) || (j->index != 0xFFu && hi == JR_NONE)) return -1;
    if (j->shift > 3u) return -1;
    const BOOLEAN c16_ = (hb == JR_NONE && hi == JR_NONE && !j->a32 && !JEA_EA_IN_RSI(j));   /* 상수 16 비트 주소 — 번역 때 접는다 (movzx 없음) */
    if (hb == JR_NONE && hi == JR_NONE) {
        if (!JEA_EA_IN_RSI(j)) { g_imp_dsp_offblk = 1u;   /* §disp-patch — 손 C 가 굽는 변위 사본은 자리표에 없다 */
            je_mov_imm(e, JR_RSI, c16_ ? (UINT32)(UINT16)j->disp : (UINT32)j->disp); }   /* §opproc — EA 가 이미 RSI 면 없다 */
    } else {
        je_rex_x(e, 4u, JR_RSI, hi, hb);
        je_u8(e, 0x8D);
        g_imp_dsp_offblk = 1u;   /* §disp-patch — 〃 */
        je_mem(e, JR_RSI, hb, hi, j->shift, j->disp, 1);
    }
    if (j->a32 == JEA_A32_STACK && JIT_IS_FLATBIT(g_xlate_mode)) {
        /* §flat-axis — FLAT 이면 SS.D = 1: 스택 주소는 32 비트 그대로 */
    } else if (j->a32 == JEA_A32_STACK) {
        /* ★스택: 주소 크기 = SS.D (런타임).  16 비트 스택이면 SP 를 접는다.  `test` 가 호스트
         *   플래그를 깨므로 호출처가 브래킷 안에서 부른다 (접근 꼬리와 같은 자리). */
        je_u8(e, 0x66); je_u8(e, 0xF7); je_modrm_d(e, 0, JR_BASE,
            (int)offsetof(jit_cpu_t, seg) + (int)VM_SEG_SS * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, attrib));
        je_u16(e, (UINT16)VM_SEG_ATTR_DB);                       /* test word [ss.attrib], DB */
        { UINT32 s32 = je_jcc_fwd(e, 0x5);                        /* jne → 32 비트 스택 */
          je_movx_rr(e, JR_RSI, JR_RSI, 2u, 4u, FALSE);          /* movzx esi, si */
          je_patch_fwd(e, s32); }
    }
    else if (!j->a32 && !c16_) je_movx_rr(e, JR_RSI, JR_RSI, 2u, 4u, FALSE);      /* movzx esi, si */
    if (j->add && !JEA_EA_IN_RSI(j)) jpr_ea_add(e, JR_RSI, j->add, j->a32);            /* §②③ — 그대로 */
    /* ★§flat-axis — FLAT 블록의 ES/SS/DS: base 0·limit 4G·데이터 RW 가 번역 시간 상수라 게이트도 `+ base` 도
     *   없다.  RSI 는 이미 선형 주소다 (a16 마스킹은 위에서 끝났다).  스택 경로(SS)도 여기서 빠진다. */
    if (JIT_IS_FLAT(g_xlate_mode) && (j->seg == VM_SEG_ES || j->seg == VM_SEG_SS || j->seg == VM_SEG_DS)) {
        g_flat_skips++;
        return 0;
    }
    return jpr_ea_segtrans(e, j, JR_RSI, JR_RDI, is_write, g_xlate_mode,
                                     sites, nsites);
}
static UINT32 jpr_tail_a(jit_emit_t *e, UINT8 w, BOOLEAN wr, BOOLEAN cpl3,
                                     UINT32 *xslow, int *nxslow)
{
    UINT32 slow[24]; UINT8 why[24];
    int n = 0;
    const UINT8 T = JR_RESTMP;
    const BOOLEAN open = (xslow != (UINT32 *)0);

    /* §wroff/§rdoff — observer 가 «번역시점에» 무장돼 있으면 그 접근을 깔때기로(무조건 jmp→slow).
     * 옛 런타임 게이트(movabs+load+test+jne, 매 접근 4명령 22B)를 없애고 스텐실을 이 형태로
     * 굽는다 — **비무장이면 이 바이트가 아예 없다(프로덕션 비용 0)**.  전환은 드문 디버그라
     * jit_{store,load}_native_refresh 가 스텐실 재-굽기 + jit_flush_all().  ★jmp(5B)·없음 둘 다
     * 옛 게이트(22B)보다 작아 insn_bound 캡(부팅에 기본 무장으로 산정)에 다 든다 — 재계산 불필요.
     *   · 쓰기(wr): store OR load 무장 (성긴 게이트) — RMW 는 쓰기 경로로 읽으니 읽기워치도 포함.
     *     순수 쓰기+읽기워치는 slow 로 가되 mem_put proc 이 정밀히 leaf 를 골라 wwatch 안 걸림(b안).
     *   · 읽기(!wr): load 무장 (§rdoff). */
    if (wr ? (g_jit_store_native_off || g_load_native_off) : g_load_native_off) {
        why[n] = MS_WROFF; slow[n++] = je_jmp_fwd(e);         /* 무조건 → slow (funnel; wwatch 는 거기) */
    }
    /* ══ §tlb-tags (2026-09-18, 레버 3) — 게이트 여섯 + 페이지 걸침이 «비교 하나» ══════════════════
     *   전에는 걸침 → valid → tag → fast → accessed → (dirty) → 권한(us·rw·WP) 을 한 줄씩 물었다(분기 6~8).
     *   이제 채움이 «이 접근 부류(읽기/쓰기 × user/supervisor)에 허용되면 페이지 주소, 아니면 TLB_TAG_NONE»
     *   을 항목에 넣어 두고(`tlb_tags_refresh`), 꼬리는 **마지막 바이트의 페이지**(lin + w−1 의 상위 20 비트)
     *   와 비교한다 — 걸치면 다음 페이지라 안 맞고, 항목이 죽었거나 권한이 없으면 NONE 이라 안 맞는다.
     *   user/supervisor 는 번역 시간 상수(모드 워드 CPL3)라 필드를 골라 굽는다.  QEMU 의 addr_read/addr_write
     *   + `addr + s_mask` 트릭 그대로. */
    /* 3. RDI = &g_tlb[(lin>>12) & (TLB_N-1)] */
    je_mov_rr_w(e, 4, T, JR_RSI); je_shift_ri(e, 5u, 4, T, 12u);   /* T = 페이지 번호 (스크래치 — 아래 movabs 가 덮는다) */
    je_tlb_slot_pg(e, JR_RDI, T);                              /* §tlb-hash */
    je_load_abs64(e, T, (UINT64)(UINTN)&g_tlb_base);          /* §tlb-ctx — 지금 벌 */
    je_alu_rr(e, JALU_ADD, 8, JR_RDI, T);
    /* 4+5. 마지막 바이트의 페이지 == 허용 태그 */
    je_mov_rr_w(e, 4, T, JR_RSI);
    if (w > 1u) je_alu_ri(e, JALU_ADD, 4, T, (UINT32)(w - 1u));
    je_alu_ri(e, JALU_AND, 4, T, 0xFFFFF000u);
    je_alu_rm(e, JALU_CMP, 4, T, JR_RDI,
              (int)(wr ? (cpl3 ? offsetof(tlb_ent_t, tag_wu) : offsetof(tlb_ent_t, tag_ws))
                       : (cpl3 ? offsetof(tlb_ent_t, tag_ru) : offsetof(tlb_ent_t, tag_rs))));
    why[n] = MS_TAG; slow[n++] = je_jcc_fwd(e, 0x5);           /* JNE → slow (걸침·미스·fast 아님·A/D·권한 전부) */
    UINT32 jd;
    /* RSI = hostpg + (lin & 0xFFF).  RDI = hostpg (≠ 0).  ★쓰기도 같다 — 코드 페이지는 쓰기 태그가 안 맞아(보호) 이미
     *   느린 길로 갔다 (§smc-guard): 줄 걸침 · 자기 블록 · 스탬프가 없다. */
    je_load_d(e, JR_RDI, 8, JR_RDI, (int)offsetof(tlb_ent_t, hostpg));
    je_alu_ri(e, JALU_AND, 4, JR_RSI, 0xFFFu);
    je_alu_rr(e, JALU_ADD, 8, JR_RSI, JR_RDI);
    if (g_mem_stat) { je_movabs(e, T, (UINT64)(UINTN)&g_ms_fast[wr ? 1 : 0]); je_u8(e, 0x49); je_u8(e, 0xFF); je_u8(e, 0x03); }   /* §mem-stat inc qword [r11] */
    jd = open ? 0u : je_jmp_fwd(e);
    /* slow: = 바로 여기 (느린 길이 이어서 나온다).  넘침은 보이게 (블록을 버린다). */
    if (n > (int)(sizeof slow / sizeof slow[0])) { e->overflow = 1; return jd; }
    if (open) {
        /* ★열린 판 — 빠른 길이 여기로 «떨어져» 본문으로 간다.  느린 jcc 들은 안 잇고 내보낸다.
         *   §mem-stat 이면 이유 스텁을 빠른 길이 안 밟게 `jmp` 로 건너뛰고, 스텁마다 `jmp` 를 내보낸다. */
        if (!g_mem_stat) {
            for (int i = 0; i < n; i++) xslow[(*nxslow)++] = slow[i];
            return 0u;
        }
        {   UINT32 over = je_jmp_fwd(e);
            for (int i = 0; i < n; i++) {
                je_patch_fwd(e, slow[i]);
                je_movabs(e, T, (UINT64)(UINTN)&g_ms_last);
                je_u8(e, 0x41); je_u8(e, 0xC6); je_u8(e, 0x03); je_u8(e, why[i]);   /* mov byte [r11], imm8 */
                xslow[(*nxslow)++] = je_jmp_fwd(e);
            }
            je_patch_fwd(e, over);
            return 0u; }
    }
    if (g_mem_stat) {
        /* §mem-stat — 분기마다 «이유» 스텁: `mov byte [g_ms_last], 이유 ; jmp slow`.  브래킷 안이라 플래그 무해, R11 자유.
         *   태그 비교(MS_TAG)는 C 입구가 TLB 항목을 다시 봐 가른다. */
        UINT32 tj[24]; int nj = 0;
        for (int i = 0; i < n; i++) {
            je_patch_fwd(e, slow[i]);
            je_movabs(e, T, (UINT64)(UINTN)&g_ms_last);
            je_u8(e, 0x41); je_u8(e, 0xC6); je_u8(e, 0x03); je_u8(e, why[i]);   /* mov byte [r11], imm8 */
            if (i + 1 < n) tj[nj++] = je_jmp_fwd(e);
        }
        for (int i = 0; i < nj; i++) je_patch_fwd(e, tj[i]);
        return jd;
    }
    for (int i = 0; i < n; i++) je_patch_fwd(e, slow[i]);
    return jd;
}
/* `mov r11d, 짐` — 짐 = k(하위 16) | proc 색인(상위 16). */
static void jpr_pk(jit_emit_t *e, UINT32 pk)
{
    je_u8(e, 0x41); je_u8(e, 0xBB); je_u32(e, pk);
}
/* `jrcxz +5 ; jmp rel32 → slow` — RCX ≠ 0 이면 느린 길.  jmp 의 자리를 내보낸다. */
static void jpr_slow_if_rcx(jit_emit_t *e, UINT32 *ex, int *nex)
{ je_u8(e, 0xE3); je_u8(e, 5u); ex[(*nex)++] = je_jmp_fwd(e); }
/* rcx ← rcx 의 상위 32 비트 (0 확장) — 64 비트 차이의 «부호/자리올림» 을 지표로 */
static void jpr_hi32(jit_emit_t *e, UINT8 r)
{ je_rorx(e, 8u, r, r, 32u); je_mov_rr_w(e, 4u, r, r); }
static UINT32 jpr_tail_b(jit_emit_t *e, UINT8 w, BOOLEAN wr, BOOLEAN cpl3,
                                       UINT32 *xs, int *nxs)
{
    if (g_win_xl && !g_win_cnt_off && !(g_land_tail && g_win_now))
        g_win_tlbtail[!g_land_tail ? 0 : 1]++;
    const UINT8 T = JR_RESTMP, C = JR_RCX;
    const unsigned LN = (unsigned)__builtin_ctz(TLB_N);
    const BOOLEAN open = (xs != (UINT32 *)0);
    UINT32 sl[4]; int n = 0;
    UINT32 jd = 0;
    if (g_land_tail && g_win_now) {
        /* §win0 · §win-frag — 창 (mmu.c · 링 0 VM 안): 창 = GS base (모드마다) · RSI = lin | 게이트<<32 · RDI = 착지 (접근 뒤·중간
         *   구멍이 rel32 를 메운다).  판정은 창 사상이 한다 — 구간 [lin, lin+w) 를 여기서 «확정» 한다: 바로 뒤 명령(재료 · 손
         *   레시피 본문의 첫 명령 — gs)이 구간을 덮고 그 명령이 폴트 자리다 (부수효과를 내기 전).  폴트면 VM 안 #PF 처리기가
         *   `jrcxz` 가 탔을 때의 상태로 착지에 보낸다. */
        /* §win-land — nop8 하나: SIB = wfl · disp32 = wfa | 착지 rel24 << 8 (착지는 처리기가 여기서 읽는다 — 빠른 길에 lea 없음).
         *   머리 5 바이트가 뜨거운 자리 패치 자리 (jmp rel32 → 자리 판정). */
        je_u8(e, 0x0F); je_u8(e, 0x1F); je_u8(e, 0x84);
        je_u8(e, g_win_wfl); je_u8(e, g_win_wfa);                                             /* 폴트 명령의 사실 (§win-frag — 패치가 읽는다) */
        g_land_site = e->len; je_u8(e, 0); je_u8(e, 0); je_u8(e, 0);                           /* 착지 rel24 (착지·중간 구멍이 메운다) */
        if (!g_win_np) je_u8(e, 0x59);                                                        /* pop rcx (§win-np 면 안 쌓았다) */
        (void)T; (void)C; (void)LN; (void)open; (void)sl; (void)n; (void)jd; (void)w; (void)wr; (void)cpl3;
        return 0u;
    }
    /* ★A 판(BMI2 없음)은 BMI2 자리만 보통 시프트·and 로 — 그 구간을 `pushfq … popfq` 로 감싸고 분기 «앞» 에서 푼다
     *   (jrcxz · jmp 는 플래그를 안 읽는다).  페이지 안 오프셋은 괄호 안에서 R11 로 미리 낸다. */
    const BOOLEAN A = !g_mem_b;
    /* RDI = &g_tlb[(lin >> 12) & (TLB_N-1)] — 회전으로 페이지 번호를 내리고, 두 시프트로 마스크와 × 항목 크기를 한 번에 */
    if (A) {
        je_u8(e, 0x9C);                                                           /* pushfq */
        je_mov_rr_w(e, 4u, C, JR_RSI); je_shift_ri(e, 5u, 4u, C, 12u);
        je_tlb_slot_pg(e, JR_RDI, C);                                              /* §tlb-hash */
    } else {
    je_tlb_pre_lin_nf(e, JR_RDI, JR_RSI, C);       /* §tlb-hash */
    je_mov_imm(e, C, 32u - LN);                         je_shlx(e, 4u, JR_RDI, JR_RDI, C);
    je_mov_imm(e, C, 32u - LN - TLB_ENT_SHIFT);         je_shrx(e, 4u, JR_RDI, JR_RDI, C);
    }
    je_load_abs64(e, C, (UINT64)(UINTN)&g_tlb_base);   /* §tlb-ctx — 지금 벌 (mov — 플래그 불변) */
    je_lea_bi(e, 8u, JR_RDI, JR_RDI, C, 0);
    /* 태그: P = (lin + w−1) & ~0xFFF (32 비트, A 와 같은 감김) · RCX = P − tag (32 비트) — 0 ⇔ 같다.
     *   ★NONE(홀수)은 어떤 P 와도 안 같다 — A 의 `cmp` 와 같은 판정이다. */
    je_lea_bi(e, 4u, T, JR_RSI, JR_NONE, (int)w - 1);
    if (A) je_alu_ri(e, JALU_AND, 4u, T, 0xFFFFF000u);
    else { je_mov_imm(e, C, 12u); je_shrx(e, 4u, T, T, C); je_shlx(e, 4u, T, T, C); }
    je_load_d(e, C, 4u, JR_RDI,
              (int)(wr ? (cpl3 ? offsetof(tlb_ent_t, tag_wu) : offsetof(tlb_ent_t, tag_ws))
                       : (cpl3 ? offsetof(tlb_ent_t, tag_ru) : offsetof(tlb_ent_t, tag_rs))));
    je_not(e, 4u, C);
    je_lea_bi(e, 4u, C, T, C, 1);                       /* ecx = P + ~tag + 1 = P − tag */
    if (g_z0_tail_build) {                              /* §z0-merge — rcx += RSI 상위(세그 게이트 결과): 둘 다 0 일 때만 0 */
        if (A) { je_mov_rr64(e, T, JR_RSI); je_shift_ri(e, 5u, 8u, T, 32u); }
        else   { je_rorx(e, 8u, T, JR_RSI, 32u); je_mov_rr_w(e, 4u, T, T); }
        je_lea_bi(e, 8u, C, C, T, 0);
    }
    if (g_land_tail) {                              /* 뒤집기: rcx = (rcx − 1) >> 63 (통과 = 1) ; jrcxz rel8 → 착지 (안 탐) */
        je_lea_d64(e, C, C, -1);
        if (A) je_shift_ri(e, 5u, 8u, C, 63u);
        else { je_mov_imm(e, T, 63u); je_shrx(e, 8u, C, C, T); }
    }
    if (A) { je_mov_rr_w(e, 4u, T, JR_RSI); je_alu_ri(e, JALU_AND, 4u, T, 0xFFFu); je_u8(e, 0x9D); }   /* r11 = lin & 0xFFF ; popfq */
    if (g_land_tail) { je_u8(e, 0xE3); g_land_site = e->len; je_u8(e, 0); }
    else jpr_slow_if_rcx(e, sl, &n);                     /* 태그(+걸침) → slow */
    /* RSI = hostpg + (lin & 0xFFF).  ★쓰기도 같다 — 코드 페이지는 쓰기 태그가 안 맞아(보호) 이미 느린 길로 갔다 (§smc-guard). */
    je_load_d(e, JR_RDI, 8u, JR_RDI, (int)offsetof(tlb_ent_t, hostpg));
    if (A) je_lea_bi(e, 8u, JR_RSI, T, JR_RDI, 0);
    else {
    je_mov_imm(e, C, 20u); je_shlx(e, 4u, JR_RSI, JR_RSI, C); je_shrx(e, 4u, JR_RSI, JR_RSI, C);
    je_lea_bi(e, 8u, JR_RSI, JR_RSI, JR_RDI, 0);
    }
    je_u8(e, 0x59);                                     /* pop rcx */
    if (g_land_tail) return 0u;                          /* 빠른 길은 본문으로 흐른다 */
    jd = open ? 0u : je_jmp_fwd(e);
    if (open) { for (int i = 0; i < n; i++) xs[(*nxs)++] = sl[i]; return 0u; }
    for (int i = 0; i < n; i++) je_patch_fwd(e, sl[i]);   /* 닫힘: slow = 꼬리 끝 (착지가 이어진다) */
    return jd;
}
static UINT32 jpr_dev_tag_check(jit_emit_t *e, UINT8 w, BOOLEAN wr)
{
    const UINT8 T = JR_RESTMP;
    const BOOLEAN cpl3 = (g_xlate_mode & JIT_MODE_CPL3) != 0u;
    je_mov_rr_w(e, 4, T, JR_RSI);
    if (w > 1u) je_alu_ri(e, JALU_ADD, 4, T, (UINT32)(w - 1u));
    je_alu_ri(e, JALU_AND, 4, T, 0xFFFFF000u);
    je_alu_ri(e, JALU_OR, 4, T, TLB_TAG_DEV);
    je_alu_rm(e, JALU_CMP, 4, T, JR_RDI,
              (int)(wr ? (cpl3 ? offsetof(tlb_ent_t, tag_wu) : offsetof(tlb_ent_t, tag_ws))
                       : (cpl3 ? offsetof(tlb_ent_t, tag_ru) : offsetof(tlb_ent_t, tag_rs))));
    UINT32 m_tag = je_jcc_fwd(e, 0x5);                          /* 장치 아님 */
    /* §pte-watch (D) — 채운 뒤로 PTE 프레임(쓰기 금지)에 쓰기가 있었나: 항목의 감시 세대 == g_pte_gen.  어긋나면 일반 길이 PTE 를
     *   되읽어 검증하고 감시를 다시 건다 (`tlb_ad_fresh` · `tlb_dev_rewatch`) — 그래서 장치 길 «안» 에는 실패가 없다. */
    je_movabs(e, T, (UINT64)(UINTN)&g_pte_gen);
    je_load_d(e, T, 4, T, 0);
    je_alu_rm(e, JALU_CMP, 4, T, JR_RDI, (int)offsetof(tlb_ent_t, wgen));
    UINT32 m_gen = je_jcc_fwd(e, 0x5);
    if (g_mem_stat) {                                           /* §mem-stat — 장치 착지가 «맞은» 수 */
        je_movabs(e, T, (UINT64)(UINTN)&g_ms_devfirst[wr ? 1 : 0]); je_u8(e, 0x49); je_u8(e, 0xFF); je_u8(e, 0x03);   /* inc qword [r11] */
    }
    UINT32 hit = je_jmp_fwd(e);
    je_patch_fwd(e, m_tag);
    je_patch_fwd(e, m_gen);
    UINT32 gen = je_jmp_fwd(e);                                 /* → 일반 착지 (호출자가 잇는다) */
    je_patch_fwd(e, hit);
    return gen;
}
/* §dev-noflags — 위 판정의 «플래그 무관» 판 (2026-09-28, 사용자 지시).  `cmp` 대신 `not`/`lea`/`jrcxz` 와 BMI2 시프트만
 *   쓴다 — 그래서 판정에 브래킷(pushf/popf)이 필요 없다 (A 판은 페이지 시프트 둘만 괄호 안).  RCX 를 스크래치로 쓰므로 게스트 ECX 가 스택에 있는 B 판 착지
 *   («pop rcx» 앞)에서만 부른다.  들어올 때 RSI = lin · RDI = &항목.  «장치 아님» 출구 둘(태그 · 감시 세대)을 돌려준다 —
 *   호출자가 일반 착지 입구(pop rcx · 브래킷 앞)로 잇는다.  맞으면 떨어진다 (RCX·R11 은 죽었다).
 *   ★mem-stat 계수는 없다 — 직행(`jit_dev_direct_ok`)은 mem-stat 판을 빼므로 이 판정도 직행에서만 쓴다. */
static void jpr_dev_tag_check_nf(jit_emit_t *e, UINT8 w, BOOLEAN wr, UINT32 *miss_tag, UINT32 *miss_gen)
{
    const UINT8 T = JR_RESTMP;
    const BOOLEAN cpl3 = (g_xlate_mode & JIT_MODE_CPL3) != 0u;
    const int toff = (int)(wr ? (cpl3 ? offsetof(tlb_ent_t, tag_wu) : offsetof(tlb_ent_t, tag_ws))
                              : (cpl3 ? offsetof(tlb_ent_t, tag_ru) : offsetof(tlb_ent_t, tag_rs)));
    je_mov_rr_w(e, 4, T, JR_RSI);                               /* r11d = lin */
    if (w > 1u) je_lea_d64(e, T, T, (int)(w - 1u));             /* + (w−1) — 아래 32 비트 시프트가 감김을 접는다 */
    jx_open(e);                                                  /* §stub-a — A 판은 이 두 시프트만 괄호 안 */
    jx_cnt(e, JR_RCX, 12u);
    jx_shx(e, 5u, 4u, T, T, 12u, JR_RCX);
    jx_shx(e, 4u, 4u, T, T, 12u, JR_RCX);                        /* 페이지 */
    jx_close(e);
    je_lea_d64(e, T, T, (int)TLB_TAG_DEV);                       /* | TLB_TAG_DEV (아래 비트가 0 이라 더하기) */
    je_load_d(e, JR_RCX, 4, JR_RDI, toff);                       /* ecx = 항목 태그 */
    je_not(e, 4, JR_RCX);
    je_lea_bi(e, 4u, JR_RCX, T, JR_RCX, 1);                      /* ecx = 기대 − 태그 */
    {   UINT32 hit = je_jrcxz_fwd(e);
        *miss_tag = je_jmp_fwd(e);
        je_patch_fwd8(e, hit); }
    /* §pte-watch (D) — 감시 세대 == g_pte_gen (32 비트) */
    je_load_d(e, JR_RCX, 4, JR_RDI, (int)offsetof(tlb_ent_t, wgen));
    je_not(e, 4, JR_RCX);
    je_movabs(e, T, (UINT64)(UINTN)&g_pte_gen);
    je_load_d(e, T, 4, T, 0);
    je_lea_bi(e, 4u, JR_RCX, T, JR_RCX, 1);                      /* ecx = gen − 항목 세대 */
    {   UINT32 hit = je_jrcxz_fwd(e);
        *miss_gen = je_jmp_fwd(e);
        je_patch_fwd8(e, hit); }
}
/* 장치 proc 호출 — 셸이 값을 스크래치에 두고 RSI = &scratch · RDI = 0 으로 돌아온다 (일반 느린 팔과 같은 규약). */
static void jpr_dev_proc_call(jit_emit_t *e, const jea_t *J, UINT32 k, BOOLEAN wr, BOOLEAN flags_live, UINT8 memf)
{
    unsigned pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u;
    UINT8 *pr = jit_proc_addr_mem_dev(jit_proc_wi(J->w), J->seg, wr ? 1u : 0u, pe);
    je_u8(e, 0xBF); je_u32(e, k);                               /* mov edi, k */
    je_movabs(e, JR_R11, (UINT64)(UINTN)pr);
    je_call_mem_d(e, JR_BASE, JIT_PROCSHELL_DISP(JIT_SHELL_IX(flags_live, memf)));
    e->homes_live = 1u;
}
/* 직행 읽기 — proc 이 값을 RSI 에 돌려준다.  셸과 같은 규약으로 마무리: [scratch] = 값 · RSI = &scratch · RDI = 0. */
static void jpr_dev_direct_get(jit_emit_t *e, const jea_t *J, BOOLEAN wr, UINT8 memf)
{
    je_movabs(e, JR_R11, (UINT64)(UINTN)jit_dev_thunk_get(jit_proc_wi(J->w), wr ? 1u : 0u, (memf & JIT_MEMF_NOVAR) ? 1u : 0u));
    je_call_reg(e, JR_R11);
    je_movabs(e, JR_RDI, (UINT64)(UINTN)&g_jit_memscratch);
    je_store_d(e, JR_RSI, 8, JR_RDI, 0);
    je_mov_rr64(e, JR_RSI, JR_RDI);
    je_alu_rr(e, JALU_XOR, 4, JR_RDI, JR_RDI);
    e->homes_live = 1u;
}
static void jpr_slow(jit_emit_t *e, UINT8 memf, const jea_t *J, UINT32 k, BOOLEAN flags_live)
{
    if (e->host_stack != 16u || !jit_res_proc_ok(J, memf)) {
        static char why_[96];
        snprintf(why_, sizeof why_, "memf=%x fl=%u w=%u seg=%u hs=%u len=%u", (unsigned)memf, (unsigned)flags_live,
                 (unsigned)J->w, (unsigned)J->seg, (unsigned)e->host_stack, (unsigned)e->len);
        jit_strict_die("잔류 느린 팔 proc 자리", why_);
    }
    /* 읽기 느린 팔(종류 1: LOAD, RMW 아님) → `mem_get`.  RSI 는 꼬리가 남긴 lin 그대로다 (읽기 꼬리의 느린 분기는 태그 비교 하나). */
    {   unsigned pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u;
        UINT8 *pr = jit_proc_addr_mem_get(jit_proc_wi(J->w), J->seg, (memf & JIT_MEMF_RMW) ? 1u : 0u, pe);
        je_u8(e, 0xBF); je_u32(e, k);                        /* mov edi, k */
        je_movabs(e, JR_R11, (UINT64)(UINTN)pr);             /* r11 = proc (축: w·seg·wr·pe) */
        je_call_mem_d(e, JR_BASE, JIT_PROCSHELL_DISP(JIT_SHELL_IX(flags_live, memf)));
        e->homes_live = 1u; }
}
/* 세그 구간 게이트 + base — B 머리.  들어올 때 RSI = 오프셋 · 나갈 때 RSI = lin ·
 *   RCX = 지표 (0 ⇔ 통과) · RDI·R11 은 깬다. */
static void jpr_seg_gate_base(jit_emit_t *e, UINT8 seg, UINT8 w, BOOLEAN is_write)
{
    const UINT8 T = JR_RESTMP, C = JR_RCX;
    int fb = (int)offsetof(jit_cpu_t, segfb) + (int)seg * JIT_SEGFB_SZ + (is_write ? 16 : 0);
    je_load_d(e, C, 8u, JR_BASE, fb);                            /* lo */
    je_not64(e, C);
    je_lea_bi(e, 8u, C, JR_RSI, C, 1);                           /* off − lo */
    jpr_hi32(e, C);
    je_load_d(e, T, 8u, JR_BASE, fb + 8);                        /* hi */
    je_lea_d64(e, JR_RDI, JR_RSI, (int)w - 1);
    je_not64(e, JR_RDI);
    je_lea_bi(e, 8u, T, T, JR_RDI, 1);                           /* hi − (off + w−1) */
    jpr_hi32(e, T);
    je_lea_bi(e, 8u, C, C, T, 0);
    je_load_d(e, T, 4u, JR_BASE, (int)offsetof(jit_cpu_t, seg) + (int)seg * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base));
    je_lea_bi(e, 4u, JR_RSI, JR_RSI, T, 0);                      /* lin = off + base (32 비트 감김) */
}
/* §z0-axis — Z0 블록의 ES·SS·DS 게이트.  하한은 0(expand-up)이고 base 는 0 이라 RSI(오프셋)가 곧 lin 이다.
 *   RCX = hi − (off + w − 1) 의 상위 32 비트 (0 ⇔ 통과 — `jpr_seg_gate_base` 의 상한 절반과 같은 식) · RDI 는 깬다. */
static void jpr_seg_gate_z0(jit_emit_t *e, UINT8 seg, UINT8 w, BOOLEAN is_write)
{
    const UINT8 C = JR_RCX;
    int fb = (int)offsetof(jit_cpu_t, segfb) + (int)seg * JIT_SEGFB_SZ + (is_write ? 16 : 0);
    je_lea_d64(e, JR_RDI, JR_RSI, (int)w - 1);
    je_load_d(e, C, 8u, JR_BASE, fb + 8);                        /* hi */
    je_not64(e, JR_RDI);
    je_lea_bi(e, 8u, C, C, JR_RDI, 1);                           /* hi − (off + w−1) */
    jpr_hi32(e, C);
}
/* §zd-axis — ZD 블록의 ES·SS·DS 게이트 (expand-down · B=1 · base 0 — 유효 = lo ≤ off ∧ off + w − 1 ≤ 4G−1).  RSI 가 곧 lin.
 *   하한만 본다: RCX = hi32(off − lo) (0 ⇔ 통과).  4G 넘김은 FLAT 처럼 접근이 거른다 — 넘는 접근은 마지막 페이지를 걸쳐
 *   TLB 꼬리의 «걸침» 느린 길로 가고, 창에서는 4 GB 창 위(비매핑)를 짚어 폴트 → 착지 — 둘 다 C 의 세그 검사가 정본이다.
 *   RDI 는 안 쓴다 · R11 은 안 깬다 (Z0 게이트와 같은 계약). */
static void jpr_seg_gate_zd(jit_emit_t *e, UINT8 seg, UINT8 w, BOOLEAN is_write)
{
    const UINT8 C = JR_RCX;
    int fb = (int)offsetof(jit_cpu_t, segfb) + (int)seg * JIT_SEGFB_SZ + (is_write ? 16 : 0);
    (void)w;
    je_load_d(e, C, 8u, JR_BASE, fb);                            /* lo */
    je_not64(e, C);
    je_lea_bi(e, 8u, C, JR_RSI, C, 1);                           /* off − lo */
    jpr_hi32(e, C);                                               /* 하한 아래 → FFFFFFFF */
}
static int jpr_ea_head_b(jit_emit_t *e, const jea_t *j, BOOLEAN is_write, UINT32 *xs, int *nxs, BOOLEAN from_file)
{
    const UINT8 T = JR_RESTMP, C = JR_RCX;
    UINT8 hb = (j->base  != 0xFFu && j->base  < 8u) ? g_jit_reg_home[j->base]  : JR_NONE;
    UINT8 hi = (j->index != 0xFFu && j->index < 8u) ? g_jit_reg_home[j->index] : JR_NONE;
    if ((j->base != 0xFFu && hb == JR_NONE) || (j->index != 0xFFu && hi == JR_NONE)) return -1;
    if (j->shift > 3u || j->seg >= 6u) return -1;
    if (from_file) {
        /* ★x87 wrap 몸 — 파일이 정본이다 (집은 flush-8 뒤라 스크래치).  base/index 를 32 비트로 RSI/RDI 에 싣고
         *   아래 같은 `lea` 로 합친다 (16 비트 주소 크기는 뒤에서 접는다 — 합의 하위 16 은 피연산자의 하위 16 에만 달렸다). */
        if (hb != JR_NONE) { je_load_d(e, JR_RSI, 4u, JR_BASE, (int)jit_reg_disp_slot(j->base, FALSE));  hb = JR_RSI; }
        if (hi != JR_NONE) { je_load_d(e, JR_RDI, 4u, JR_BASE, (int)jit_reg_disp_slot(j->index, FALSE)); hi = JR_RDI; }
    }
    const BOOLEAN c16_ = (hb == JR_NONE && hi == JR_NONE && !j->a32 && !JEA_EA_IN_RSI(j));   /* 상수 16 비트 주소 — 번역 때 접는다 (movzx 없음) */
    if (hb == JR_NONE && hi == JR_NONE) {
        if (!JEA_EA_IN_RSI(j)) { g_imp_dsp_offblk = 1u;   /* §disp-patch — 손 C 가 굽는 변위 사본은 자리표에 없다 */
            je_mov_imm(e, JR_RSI, c16_ ? (UINT32)(UINT16)j->disp : (UINT32)j->disp); }   /* §opproc — EA 가 이미 RSI 면 없다 */
    } else {
        je_rex_x(e, 4u, JR_RSI, hi, hb);
        je_u8(e, 0x8D);
        g_imp_dsp_offblk = 1u;   /* §disp-patch — 〃 */
        je_mem(e, JR_RSI, hb, hi, j->shift, j->disp, 1);
    }
    if (j->a32 == JEA_A32_STACK && JIT_IS_SS32B0(g_xlate_mode)) {
        /* §flat-axis · §z0-axis — SS.D = 1 (번역 시간 상수): 스택 주소는 32 비트 그대로 */
    } else if (j->a32 == JEA_A32_STACK) {                        /* 스택: SP 폭 = SS.D */
        jit_emit_ss_fold_rsi(e);
    }
    else if (!j->a32 && !c16_) je_movx_rr(e, JR_RSI, JR_RSI, 2u, 4u, FALSE);
    if (j->add && !JEA_EA_IN_RSI(j)) jpr_ea_add(e, JR_RSI, j->add, j->a32);
    if (JIT_IS_FLAT(g_xlate_mode) && (j->seg == VM_SEG_ES || j->seg == VM_SEG_SS || j->seg == VM_SEG_DS)) {
        g_flat_skips++;
        return 0;
    }
    /* ★§zdw — ZD 창 블록의 창 꼬리 자리 (부른 쪽이 `g_jpr_win`) 는 하한 게이트를 안 낸다 — ZD 창의 비운 아래 페이지가 대신한다.
     *   «합친 판» 으로 적는다 (`g_z0_stashed`): 착지 · 꼬리가 RSI 상위를 보게 — 아래 페이지 폴트가 거기에 실패를 적는다. */
    if (g_jpr_win && g_z0_merge && JIT_IS_ZDW(g_xlate_mode) && (j->seg == VM_SEG_ES || j->seg == VM_SEG_SS || j->seg == VM_SEG_DS)) {
        g_flat_skips++; g_z0_stashed = TRUE;
        return 0;
    }
    (void)T; (void)C;
    {   const BOOLEAN dseg_ = (j->seg == VM_SEG_ES || j->seg == VM_SEG_SS || j->seg == VM_SEG_DS);
        const unsigned shape = (JIT_IS_ZD(g_xlate_mode) && dseg_) ? 2u : (JIT_IS_Z0(g_xlate_mode) && dseg_) ? 1u : 0u;
        if (g_z0_merge || !g_mem_b) {                            /* §z0-merge — 분기 대신 RSI 상위로.  A 판은 언제나 (지표를 RCX 아래로 내릴 `rorx` 가 없다) */
            jit_emit_seg_gate_merge(e, j->seg, j->w, is_write, shape);
            g_z0_stashed = TRUE;
            return 0;
        }
        if (shape == 2u)      jpr_seg_gate_zd(e, j->seg, j->w, is_write);   /* §zd-axis — 하한 하나 · base 0 */
        else if (shape == 1u) jpr_seg_gate_z0(e, j->seg, j->w, is_write);   /* §z0-axis — 하한 0 · base 0: 상한 하나 */
        else                  jpr_seg_gate_base(e, j->seg, j->w, is_write); /* ★§seg-real — 두 모드 다 구간 게이트 (`segfb` 가 모드를 안다) */
    }
    jpr_slow_if_rcx(e, xs, nxs);
    return 0;
}
/* 닫힌 읽기 (B).  push rcx · 머리 · 꼬리(빠른 길 → done) · slow: pop rcx · 브래킷 · proc · 브래킷 · done: */
static BOOLEAN jpr_front_j_b(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf)
{
    UINT32 xs[4]; int nx = 0;
    UINT32 jd = 0;
    int i = jit_mem_b_tail_idx(J->w);
    if (i < 0 || !g_jit_res_tail_b_rd[i].built) jit_strict_die("B 읽기 꼬리 놓기", "스텐실이 없다");
    const BOOLEAN win = jit_win_front(FALSE, J->w) && jit_res_proc_ok(J, memf) && k != JBODY_K_SENT && k <= 0xFFFFu
                     && g_land_n < JIT_LAND_MAX;                   /* §win-frag */
    const BOOLEAN np = win && jit_win_np_ok(J);                  /* §win-np */
    if (!np) je_u8(e, 0x51);                                     /* push rcx — 게스트 ECX 의 집 */
    ACC_T0(_th);
    g_z0_merge = TRUE; g_z0_stashed = FALSE;                     /* §z0-merge */
    g_jpr_win = win;
    if (jpr_ea_head_b(e, J, FALSE, xs, &nx, FALSE) != 0) { g_jpr_win = FALSE; g_z0_merge = FALSE; g_jlink_place_why = "res-front-j(B): EA 머리를 못 냈다"; return FALSE; }
    g_jpr_win = FALSE;
    g_z0_merge = FALSE;
    const BOOLEAN z0m = g_z0_stashed;
    ACC_ADD(g_jit_cyc_acc_head, _th);
    if ((z0m || nx == 0) && !g_land_far && jit_res_proc_ok(J, memf) && k != JBODY_K_SENT && jit_land_room(k)) {
        /* 뒤집은 꼬리 (합친 판) — 착지는 DONE(재료 머리) 자리에서 곧장 */
        const unsigned ix = JIT_SHELL_IX(*flags_live, memf);
        const unsigned wi = jit_proc_wi(J->w), pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u;
        const unsigned cpl3 = (g_xlate_mode & JIT_MODE_CPL3) ? 1u : 0u;
        jit_land_t *is = &g_land[g_land_n];
        g_z0_tail_build = TRUE; g_land_tail = TRUE; g_win_np = np; g_win_now = win;
        (void)jpr_tail_b(e, J->w, FALSE, (BOOLEAN)cpl3, (UINT32 *)0, (int *)0);
        g_z0_tail_build = FALSE; g_land_tail = FALSE; g_win_np = FALSE; g_win_now = FALSE;
        is->np = (UINT8)np; is->win = (UINT8)win;
        if (win) g_win_did = TRUE;
        is->site = g_land_site; is->done = e->len;
        is->pk = (k & 0xFFFFu) | ((wi * 12u + (unsigned)J->seg * 2u + pe) << 16);
        is->dev = (UINT8)(jit_dev_first_ok(J->w, FALSE) && jit_dev_direct_ok());
        is->ix = (UINT8)ix; is->wi = (UINT8)wi; is->cpl3 = (UINT8)cpl3; is->kind = 0u;
        g_land_n++;
        (void)jpr_land_now(e);                                   /* DONE = 여기 (재료 머리) */
        e->homes_live = 1u;
        g_mem_b_front++;
        return !e->overflow;
    }
    if (np) { jit_strict_die("§win-np", "push 를 건너뛴 읽기 자리가 뒤집은 꼬리를 못 냈다"); g_jlink_place_why = "res-front-j(B): §win-np 어긋남"; return FALSE; }
    ACC_T0(_tt);
    if (!jbody_place(e, z0m ? &g_jit_res_tail_b_rd_m[i] : &g_jit_res_tail_b_rd[i], 0u, 0u, &jd)) jit_strict_die("B 읽기 꼬리 놓기", g_jlink_place_why ? g_jlink_place_why : "-");
    ACC_ADD(g_jit_cyc_acc_tail, _tt);
    /* §rd-stub — 느린 착지는 공용 스텁이다 (장치 판정이 스텁의 첫 분기).  자리는 `pop rcx ; pushfq ; mov r11d, 짐 ;
     *   call [rbp+표] ; popfq` — 꼬리의 태그 출구는 장치 우선 판, 머리의 세그 출구는 일반 판 (세그 폴트가 장치보다 앞선다). */
    if (!jit_res_proc_ok(J, memf) || k > 0xFFFFu) { g_jlink_place_why = "res-front-j(B): 스텁 자격 밖"; return FALSE; }
    ACC_T0(_ts);
    {   const unsigned ix = JIT_SHELL_IX(*flags_live, memf);
        const unsigned wi = jit_proc_wi(J->w), pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u;
        const UINT32 pk = (k & 0xFFFFu) | ((wi * 12u + (unsigned)J->seg * 2u + pe) << 16);
        const BOOLEAN dev = jit_dev_first_ok(J->w, FALSE) && jit_dev_direct_ok();
        const unsigned cpl3 = (g_xlate_mode & JIT_MODE_CPL3) ? 1u : 0u;
        UINT32 jd2 = 0;
        if (z0m) {                                               /* §z0-merge — 꼬리의 한 출구: 상위 ≠ 0 이면 세그 쪽(일반 착지) */
            ja_hi_part(e, JR_RCX, JR_RSI, JR_RCX);              /* rcx = RSI 상위 << 32 */
            je_mov_rr_w(e, 4u, JR_RSI, JR_RSI);                  /* mov esi,esi — lin 만 */
            if (dev) { je_u8(e, 0xE3); je_u8(e, 5u); xs[nx++] = je_jmp_fwd(e); }   /* jrcxz +5 (장치 우선) ; jmp 일반 */
        }
        if (!dev) for (int q = 0; q < nx; q++) je_patch_fwd(e, xs[q]);   /* 한 자리로 */
        je_u8(e, 0x59); je_u8(e, 0x9C);                          /* pop rcx ; pushfq */
        jpr_pk(e, pk);            /* mov r11d, 짐 (k | proc 색인) */
        je_call_mem_d(e, JR_BASE, JIT_RDSTUB_DISP(dev ? (4u + (jit_proc_wi(J->w) * 2u + cpl3) * 4u + ix) : ix));
        je_u8(e, 0x9D);                                          /* popfq */
        if (dev && nx) {
            jd2 = je_jmp_fwd(e);
            for (int q = 0; q < nx; q++) je_patch_fwd(e, xs[q]);
            je_u8(e, 0x59); je_u8(e, 0x9C);
            jpr_pk(e, pk);
            je_call_mem_d(e, JR_BASE, JIT_RDSTUB_DISP(ix));
            je_u8(e, 0x9D);
        }
        je_patch_fwd(e, jd);                                     /* done: */
        if (jd2) je_patch_fwd(e, jd2);
        e->homes_live = 1u; }
    ACC_ADD(g_jit_cyc_acc_slow, _ts);
    g_mem_b_front++;
    return !e->overflow;
}
static BOOLEAN jpr_land_flush(jit_emit_t *e)
{
    UINT32 over = 0, at0 = e->len, tox[2 * JIT_LAND_MAX]; unsigned ntox = 0;
    if (!g_land_n) return TRUE;
    if (!g_land_no_over) over = je_jmp_fwd(e);                    /* jmp 너머 */
    for (unsigned q = 0; q < g_land_n; q++) {
        const jit_land_t *is = &g_land[q];
        UINT32 dist = e->len - (is->site + 1u), jg = 0;
        if (is->win) {                                                          /* §win-frag — 창 자리: 착지는 rel32 (rel8 제약 없음) */
            jit_win_patch(e, is->site);
        } else {
        if (dist > 127u) { g_land_n = 0; return FALSE; }
        e->buf[is->site] = (UINT8)dist;
        }
        if (is->kind == 1u) {                                                   /* x87 포인터 — 공용 느린 스텁이 서술자로 처음부터 */
            je_u8(e, 0x59);                                                     /* pop rcx */
            je_flags_merge(e, JIT_RFLAGS_DISP);
            je_movabs(e, JR_RSI, is->p);
            je_u8(e, 0xBF); je_u32(e, is->k);
            je_mov_imm(e, JR_R11, is->len);
            je_call_mem_d(e, JR_BASE, JIT_SLOWSTUB_DISP(JIT_SLOWSTUB_X87 + (unsigned)(is->wf & 7u) * 2u + (is->homes ? 1u : 0u)));
            if (is->win) jit_strict_die("§x87-land", "x87 창 자리의 착지가 블록 안에 왔다 — 공용 착지여야 한다");
            if (is->res) { je_mov_rr64(e, JR_RDI, JR_RSI); je_load_flags(e, JIT_RFLAGS_DISP); je_mov_rr64(e, JR_RSI, JR_RDI); }
            else         { je_mov_rr64(e, JR_RAX, JR_RSI); je_load_flags(e, JIT_RFLAGS_DISP); }
            jit_land_back(e, is, at0, (BOOLEAN)(q + 1u == g_land_n), tox, &ntox);
            continue;
        }
        ja_hi_part(e, JR_RCX, JR_RSI, JR_RCX);                                  /* rcx = RSI 상위 << 32 — ≠ 0 → 세그 쪽 (일반 착지) */
        je_mov_rr_w(e, 4u, JR_RSI, JR_RSI);                                     /* mov esi,esi — lin 만 */
        if (is->dev) { je_u8(e, 0xE3); je_u8(e, 5u); jg = je_jmp_fwd(e); }      /* jrcxz +5 (장치 우선) ; jmp 일반 */
        je_u8(e, 0x59); je_u8(e, 0x9C);                                         /* pop rcx ; pushfq */
        jpr_pk(e, is->pk);
        je_call_mem_d(e, JR_BASE, JIT_RDSTUB_DISP(is->dev ? (4u + ((unsigned)is->wi * 2u + is->cpl3) * 4u + is->ix) : is->ix));
        if (is->win && is->kind != 2u) jit_strict_die("§mat-hole", "재료 없는 창 착지 — gs 자리로 돌아갈 수 없다");
        je_u8(e, 0x9D);                                                         /* popfq */
        if (is->kind == 2u) (void)jlink_mat_put(e, &is->mat, FALSE);            /* §mat-hole — 재료 사본 (gs 없이 · RSI = 호스트 포인터/scratch) */
        jit_land_back(e, is, at0, (BOOLEAN)(q + 1u == g_land_n && !jg), tox, &ntox);
        if (jg) {
            je_patch_fwd(e, jg);
            je_u8(e, 0x59); je_u8(e, 0x9C);
            jpr_pk(e, is->pk);
            je_call_mem_d(e, JR_BASE, JIT_RDSTUB_DISP(is->ix));
            je_u8(e, 0x9D);
            if (is->kind == 2u) (void)jlink_mat_put(e, &is->mat, FALSE);
            jit_land_back(e, is, at0, (BOOLEAN)(q + 1u == g_land_n), tox, &ntox);
        }
    }
    if (!g_land_no_over) je_patch_fwd(e, over);
    for (unsigned q = 0; q < ntox; q++) je_patch_fwd(e, tox[q]);
    g_land_n = 0;
    return TRUE;
}
/* ★착지는 그 접근의 몸이다 — DONE 자리에서 곧장 낸다: `jmp 너머 ; 착지 ; 너머:` (빠른 길은 `jmp` 하나로 건너뛴다).  jrcxz 와 착지
 *   사이는 재료 하나뿐이라 rel8 이 늘 닿는다.  plan 레인 창 판 proc 의 창 착지만 proc 끝으로 미룬다 (§opproc ④ — ret 뒤). */
static BOOLEAN jpr_land_now(jit_emit_t *e)
{
    if (g_pbake_on && g_pbake_land_defer && g_land[g_land_n - 1u].win) return TRUE;
    if (!jpr_land_flush(e)) { g_land_fail = TRUE; return FALSE; }
    return TRUE;
}
/* 열린 쓰기 (B).  빠른 길은 브래킷 없이 본문 A 로 떨어진다.  느린 자리는 전부 `ro_lin` — 중간 구멍이 `slow:` 에서
 * `pop rcx` 뒤 브래킷을 연다 (`ro_b`). */
static BOOLEAN jpr_front_open_b(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf)
{
    UINT32 xs[JLINK_MAX_EXIT + 8u]; int nx = 0;
    jlink_host_t H;
    UINT32 ex[JLINK_MAX_EXIT]; int n = 0;
    int i = jit_mem_b_tail_idx(J->w);
    (void)k;
    if (i < 0 || !g_jit_res_tail_b_wo[i].built) jit_strict_die("B 쓰기 꼬리 놓기", "스텐실이 없다");
    if (!jit_res_proc_ok(J, memf)) { g_jlink_place_why = "res-front-open(B): proc 자격 밖"; return FALSE; }
    e->ro_nseg = 0; e->ro_nlin = 0; e->ro_dev = 0u; e->ro_direct = 0u; e->ro_z0m = 0u; e->ro_land = 0u; e->ro_win = 0u;
    const BOOLEAN win = jit_win_front(TRUE, J->w) && g_land_n < JIT_LAND_MAX;   /* §win-frag — 바로 뒤 명령이 덮을 때만 */
    const BOOLEAN np = win && jit_win_np_ok(J);                  /* §win-np */
    g_win_ro_np = FALSE;
    if (!np) je_u8(e, 0x51);                                     /* push rcx */
    ACC_T0(_th);
    g_z0_merge = TRUE; g_z0_stashed = FALSE;                     /* §z0-merge */
    g_jpr_win = win;
    if (jpr_ea_head_b(e, J, TRUE, xs, &nx, FALSE) != 0) { g_jpr_win = FALSE; g_z0_merge = FALSE; g_jlink_place_why = "res-front-open(B): EA 머리를 못 냈다"; return FALSE; }
    g_jpr_win = FALSE;
    g_z0_merge = FALSE;
    e->ro_z0m = (UINT8)g_z0_stashed;
    if (np && !((e->ro_z0m || nx == 0) && !g_land_far)) {
        jit_strict_die("§win-np", "push 를 건너뛴 쓰기 자리가 뒤집은 꼬리를 못 냈다"); g_jlink_place_why = "res-front-open(B): §win-np 어긋남"; return FALSE; }
    if ((e->ro_z0m || nx == 0) && !g_land_far) {
        /* 열린 쓰기 — 꼬리를 그 자리에서 (합친 판 + 뒤집기): 빠른 길은 본문 A 로 흐르고, `jrcxz rel8` 은 중간 구멍의
         *   착지가 메운다 (본문 A + `jmp done` 너머 — 보통 수십 바이트).  출구는 그 하나뿐이라 ro_lin 은 비어 있다. */
        g_z0_tail_build = TRUE; g_land_tail = TRUE; g_win_np = np; g_win_now = win;
        (void)jpr_tail_b(e, J->w, TRUE, (BOOLEAN)((g_xlate_mode & JIT_MODE_CPL3) != 0u), (UINT32 *)0, (int *)0);
        g_z0_tail_build = FALSE; g_land_tail = FALSE; g_win_np = FALSE; g_win_now = FALSE;
        g_win_ro_np = np;
        e->ro_land = g_land_site; e->ro_win = (UINT8)win;
        if (win) g_win_did = TRUE;
        e->ro_dev = (UINT8)jit_dev_first_ok(J->w, TRUE);
        e->ro_tagx = 0u;
        e->ro_fl = *flags_live;
        e->ro_b = 1u;
        e->ro_body = e->len;
        e->ro_open = 1u;
        g_mem_b_front++;
        return !e->overflow;
    }
    ACC_ADD(g_jit_cyc_acc_head, _th);
    ACC_T0(_tt);
    (void)H; (void)ex; (void)n;
    int nhead = nx;                                              /* 꼬리 출구는 이 뒤 — 첫 칸이 태그(+줄 걸침) 출구 */
    jit_mem_b_place_wo(e, i, (BOOLEAN)e->ro_z0m, xs, &nx);
    ACC_ADD(g_jit_cyc_acc_tail, _tt);
    if (nx > 16) { g_jlink_place_why = "res-front-open(B): 분기 자리가 넘친다"; return FALSE; }
    e->ro_dev = (UINT8)(jit_dev_first_ok(J->w, TRUE) && nx > nhead);
    for (int q = 0; q < nx; q++) {
        if (e->ro_dev && q == nhead) { e->ro_tagx = xs[q]; continue; }   /* §mmio-first — 중간 구멍이 장치 착지로 잇는다 */
        e->ro_lin[e->ro_nlin++] = xs[q];
    }
    e->ro_fl = *flags_live;
    e->ro_b = 1u;
    e->ro_body = e->len;
    e->ro_open = 1u;
    g_mem_b_front++;
    return !e->overflow;
}
/* 잔류 «앞» 구멍 — recipe 0 + JIT_MEMF_RES.  RSI ← 호스트 포인터 | &scratch. */
static BOOLEAN jpr_front_j(jit_emit_t *e,
                                    const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf)
{
    /* ★⑤ — 닫힌 모양은 «읽기» 전용이다.  쓰기 부류는 컴파일러가 DUP 로 세 구멍(열린 앞·중간·뒤)을 낸다. */
    if (memf & (JIT_MEMF_STORE | JIT_MEMF_RMW)) { g_jlink_place_why = "res-front-j: 쓰기 부류는 열린 모양이어야 한다"; return FALSE; }
    if (J->w != 1u && J->w != 2u && J->w != 4u && J->w != 6u && J->w != 8u) return FALSE;   /* ★6(먼 포인터)·8(cmpxchg8b) 도 — 꼬리는 폭 일반, 겹은 lmem 이 6/8 을 안다, 본문이 [rsi]/[rsi+4] 로 읽는다 */
    if (jit_mem_b_use(e, J, FALSE)) return jpr_front_j_b(e, J, k, flags_live, memf);   /* §mem-b */
    g_mem_a_front++;
    je_eflags_save(e);
    UINT32 segs[4]; int nseg = 0;
    /* ★EA 는 «집» 에서 (DESIGN-RESIDENCY §3).  `jit_emit_fast_ea_head_to_j`(레지스터 파일 적재)가 아니다 —
     *   브릿지가 base/index 를 적재했으므로 그쪽은 같은 값을 두 번 읽는 셈이 된다. */
    ACC_T0(_th);
    /* ★EA 머리는 언제나 낸다 — 느린 팔(proc)이 RSI = lin 을 전제한다.  꼬리(빠른 길)만 AC 블록의 폭 6 에서 빠진다:
     *   그때는 머리 뒤에서 곧장 느린 팔로 (`jmp slow`). */
    if (jpr_ea_head(e, J, FALSE, segs, &nseg) != 0) { g_jlink_place_why = "res-front-j: EA 머리를 못 냈다"; return FALSE; }
    BOOLEAN fast = jit_ac_w_ok(J->w);
    int nseg_seg = nseg;                                        /* §proc — 세그 게이트 자리 수 (RSI = «오프셋»); 그 뒤는 AC (RSI = lin) */
    if (fast) jpr_ac_gate(e, J->w, segs, &nseg);           /* §ac-axis */
    ACC_ADD(g_jit_cyc_acc_head, _th);
    UINT32 jdone = 0;
    ACC_T0(_tt);
    if (fast) jdone = jit_emit_res_tail(e, J->w, FALSE);         /* §res-tail-stencil — 읽기 꼬리: 느린 분기 = 태그 비교 하나 (RSI = lin) */
    ACC_ADD(g_jit_cyc_acc_tail, _tt);
    /* §mmio-first — 여기(꼬리 끝)에 닿는 것은 태그 불일치 하나뿐이다 (세그·AC 출구는 아래 착지들로).  장치면 전용 길. */
    UINT32 jdev_done = 0;
    if (fast && jit_dev_first_ok(J->w, FALSE)) {
        UINT32 gen = jpr_dev_tag_check(e, J->w, FALSE);
        if (jit_dev_direct_ok()) jpr_dev_direct_get(e, J, FALSE, memf);   /* §dev-direct */
        else                     jpr_dev_proc_call(e, J, k, FALSE, (BOOLEAN)*flags_live, memf);
        jdev_done = je_jmp_fwd(e);
        je_patch_fwd(e, gen);
    }
    if (g_mem_stat && nseg) {
        /* §mem-stat — seg 게이트·AC 의 slow 분기는 «seg/AC» 로 적는다.  ★세그 게이트의 RSI 는 오프셋이라 착지도 같이. */
        UINT32 over = fast ? je_jmp_fwd(e) : 0u;                 /* 빠른 길이 스텁을 밟지 않게 */
        for (int si = 0; si < nseg_seg; si++) je_patch_fwd(e, segs[si]);
        je_alu_rm(e, JALU_ADD, 4, JR_RSI, JR_BASE,
                  (int)offsetof(jit_cpu_t, seg) + (int)J->seg * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base));
        for (int si = nseg_seg; si < nseg; si++) je_patch_fwd(e, segs[si]);
        je_movabs(e, JR_R11, (UINT64)(UINTN)&g_ms_last);
        je_u8(e, 0x41); je_u8(e, 0xC6); je_u8(e, 0x03); je_u8(e, (UINT8)MS_SEG);   /* mov byte [r11], MS_SEG */
        if (fast) je_patch_fwd(e, over);
    } else if (fast && nseg_seg > 0) {
        /* ★§proc — DSL 겹은 RSI = lin 을 받는다.  꼬리 미스(폴스루)·AC 게이트는 lin 이지만 세그 게이트는
         *   base 를 더하기 «전» 의 오프셋이다 (ea_segtrans).  세그 자리는 착지 하나(`add esi, [rbp+base]`)를
         *   지나 공통 자리로 — proc 이 오프셋을 되세고 세그먼트 검사를 다시 해 폴트를 낸다. */
        UINT32 over = je_jmp_fwd(e);                             /* 꼬리 폴스루(lin) → 공통 */
        for (int si = 0; si < nseg_seg; si++) je_patch_fwd(e, segs[si]);
        je_alu_rm(e, JALU_ADD, 4, JR_RSI, JR_BASE,
                  (int)offsetof(jit_cpu_t, seg) + (int)J->seg * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base));
        je_patch_fwd(e, over);
        for (int si = nseg_seg; si < nseg; si++) je_patch_fwd(e, segs[si]);   /* AC → 공통 (lin) */
    } else if (fast && nseg > 0) {
        /* 세그 게이트 없음(평탄) · AC 게이트만 — 꼬리 폴스루와 같은 자리(lin)로.  ★안 이으면 jnz 가 다음 명령으로 떨어져
         *   비정렬 «히트» 가 #AC 없이 빠른 길을 탄다 (미스는 proc ③ 이 내므로 TLB 가 늘 비워지는 장면에선 안 보인다). */
        for (int si = 0; si < nseg; si++) je_patch_fwd(e, segs[si]);
    } else if (nseg_seg > 0) {
        /* 꼬리 없음(AC 블록의 폭 6) — 머리 폴스루는 lin, 세그 게이트는 착지로 */
        UINT32 over = je_jmp_fwd(e);
        for (int si = 0; si < nseg_seg; si++) je_patch_fwd(e, segs[si]);
        je_alu_rm(e, JALU_ADD, 4, JR_RSI, JR_BASE,
                  (int)offsetof(jit_cpu_t, seg) + (int)J->seg * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base));
        je_patch_fwd(e, over);
    }
    ACC_T0(_ts);
    jpr_slow(e, memf, J, k, (BOOLEAN)*flags_live);      /* §proc — mem_get */
    ACC_ADD(g_jit_cyc_acc_slow, _ts);
    if (fast) je_patch_fwd(e, jdone);                            /* done: */
    if (jdev_done) je_patch_fwd(e, jdev_done);
    je_eflags_restore(e);
    return !e->overflow;
}
/* ══ ★★§mat-hole — 읽기 «재료» 레시피 (2026-10-04, 사용자 설계) ═══════════════════════════════════════════════════════
 * 계약: 들어올 때 = 레시피 0(mem_read) 의 주소 재료 + «재료» (구멍 바로 뒤 `[rsi]` 접근 한 명령 — 값 구멍이 채워진 사본).  나갈 때 =
 *   그 명령이 게스트 [lin, lin+w) 를 읽은 결과 (본문은 재료 «뒤» 로 이어진다).  레시피가 재료를 어디에 몇 번 놓을지 정한다:
 *     창    — 꼬리(자리 nop8 · [pop rcx]) 뒤에 `gs`·재료 하나 = 빠른 길이자 폴트 자리 (재시작 = 구멍 머리).  착지(kind 2)는
 *             읽기 스텁 뒤 «gs 없는» 재료 사본을 RSI(호스트 포인터 · scratch)로 돌리고 재료 너머로.
 *     비-창 — 닫힌 읽기 구멍(TLB 꼬리) 뒤에 재료 그대로. */
static BOOLEAN jpr_read_mat(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf,
                                     const jlink_material_t *m, UINT8 wfa, UINT8 wfl)
{
    /* 창 꼴은 한 명령 재료만 (그 명령이 폴트 자리 · 자리 패치가 그 길이를 읽는다) — 잇따른 읽기 재료(먼 포인터)는 비-창 */
    const BOOLEAN win = jit_win_frag_on() && jit_mem_b_form_ok(e, J, FALSE) && jit_res_proc_ok(J, memf)
                     && k != JBODY_K_SENT && k <= 0xFFFFu && g_land_n < JIT_LAND_MAX && J->w <= 8u
                     && (wfl & 0xFu) == m->len;
    if (!win) {
        if (!g_win_cnt_off) g_mat_hole_n[1]++;
        if (!jpr_front_j(e, J, k, flags_live, memf)) return FALSE;
        (void)jlink_mat_put(e, m, FALSE);
        return !e->overflow;
    }
    {   UINT32 xs[4]; int nx = 0;
        const BOOLEAN np = jit_win_np_ok(J);                     /* §win-np */
        if (!np) je_u8(e, 0x51);                                 /* push rcx */
        g_z0_merge = TRUE; g_z0_stashed = FALSE;
        g_jpr_win = TRUE;
        if (jpr_ea_head_b(e, J, FALSE, xs, &nx, FALSE) != 0) { g_jpr_win = FALSE; g_z0_merge = FALSE; g_jlink_place_why = "mat-read: EA 머리를 못 냈다"; return FALSE; }
        g_jpr_win = FALSE;
        g_z0_merge = FALSE;
        if (!(g_z0_stashed || nx == 0)) { jit_strict_die("§mat-hole", "합치기를 원했는데 머리가 출구를 냈다"); return FALSE; }
        if (!jit_land_room(k)) return FALSE;
        const unsigned ix = JIT_SHELL_IX(*flags_live, memf);
        const unsigned wi = jit_proc_wi(J->w), pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u;
        const unsigned cpl3 = (g_xlate_mode & JIT_MODE_CPL3) ? 1u : 0u;
        jit_land_t *is = &g_land[g_land_n];
        g_z0_tail_build = TRUE; g_land_tail = TRUE; g_win_np = np; g_win_now = TRUE; g_win_wfa = wfa;
        g_win_wfl = (UINT8)((wfl & 0xF0u) | ((m->len + 1u) & 0xFu));   /* 자리 패치가 읽는 길이 = gs 를 붙인 빠른 길 사본 */
        (void)jpr_tail_b(e, J->w, FALSE, (BOOLEAN)cpl3, (UINT32 *)0, (int *)0);
        g_z0_tail_build = FALSE; g_land_tail = FALSE; g_win_np = FALSE; g_win_now = FALSE; g_win_wfa = 0u; g_win_wfl = 0u;
        (void)jlink_mat_put(e, m, TRUE);                         /* 빠른 길 = 폴트 자리 */
        is->np = (UINT8)np; is->win = 1u;
        is->site = g_land_site; is->done = e->len;                /* DONE = 재료 너머 (착지는 gs 없는 사본을 낸다) */
        is->pk = (k & 0xFFFFu) | ((wi * 12u + (unsigned)J->seg * 2u + pe) << 16);
        is->dev = (UINT8)(jit_dev_first_ok(J->w, FALSE) && jit_dev_direct_ok());
        is->ix = (UINT8)ix; is->wi = (UINT8)wi; is->cpl3 = (UINT8)cpl3; is->kind = 2u;
        is->mat = *m;
        g_land_n++;
        (void)jpr_land_now(e);                                   /* DONE = 여기 (재료 너머) */
        e->homes_live = 1u;
        g_mem_b_front++;
        if (!g_win_cnt_off) g_mat_hole_n[0]++;
        return !e->overflow;
    }
}
/* `reload` — 재료의 값 레지스터가 R11 이고 값이 STRWVAL 칸에 있다 (손 레시피 — 스택 쓰기 · 문자열 쓰기): 착지 사본 앞에서
 *   (느린 길이 R11 을 깼다), 그리고 창이 아니면 빠른 사본 앞에서도 (TLB 꼬리가 깬다) 칸에서 되올린다. */
static BOOLEAN jpr_write_mat(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf,
                                      const jlink_material_t *m, UINT8 wfa, UINT8 wfl, BOOLEAN defer, BOOLEAN reload)
{
    BOOLEAN r, win;
    UINT8 fl2;
    g_win_need = 2u; g_win_wfa = wfa; g_win_wfl = (UINT8)((wfl & 0x30u) | ((m->len + 1u) & 0xFu)); g_win_did = FALSE;
    r = jpr_front_open(e, J, k, flags_live, memf);
    g_win_need = 0u; g_win_wfa = 0u; g_win_wfl = 0u;
    if (!r) return FALSE;
    win = (BOOLEAN)(e->ro_win != 0u);
    if (reload && !win) je_load_d(e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);
    (void)jlink_mat_put(e, m, win);                              /* 빠른 길 — 창이면 gs (폴트 자리) */
    fl2 = (wfl & 0x40u) ? 1u : *flags_live;
    if (g_pbake_on && g_pbake_land_defer && win && !g_pmat.on) {    /* §opproc — 느린 몫은 proc 끝에서 (`jit_proc_mat_slow`) */
        g_pmat.on = TRUE; g_pmat.J = *J; g_pmat.k = k; g_pmat.memf = memf; g_pmat.fl2 = fl2;
        g_pmat.defer = defer; g_pmat.reload = reload; g_pmat.m = *m;
        *flags_live = fl2;
        return !e->overflow;
    }
    e->ro_mat = (const void *)m; e->ro_reload = (UINT8)reload; e->ro_njoin = 0u;
    r = jpr_mid(e, J, k, memf);                       /* 착지 — 느린 길 · 장치 · join (창이면 join 이 재료 사본) */
    e->ro_mat = (const void *)0;
    if (!r) return FALSE;
    if (reload) je_load_d(e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);
    (void)jlink_mat_put(e, m, FALSE);                            /* 재료 사본 (RSI = scratch · 호스트 페이지 — gs 없이) */
    if (!jpr_end(e, J, k, &fl2, defer, (UINT8)(JIT_MEMF_STORE | JIT_MEMF_RES | (memf & JIT_MEMF_NOVAR))))
        return FALSE;                                            /* 커밋 · done: */
    *flags_live = fl2;
    if (!g_win_cnt_off) g_mat_hole_n[win ? 2 : 3]++;
    return !e->overflow;
}
/* 앞 구멍 (열림).  나갈 때 e->ro_open = 1 · 빠른 길은 브래킷이 닫힌 채 본문 A 로 떨어진다. */
static BOOLEAN jpr_front_open(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, UINT8 memf)
{
    UINT32 segs[8]; int nseg = 0;
    (void)k;
    if (J->w != 1u && J->w != 2u && J->w != 4u && J->w != 6u && J->w != 8u) return FALSE;
    if (e->ro_open) { g_jlink_place_why = "res-front-open: 앞 구멍이 이미 열려 있다"; return FALSE; }
    if (jit_mem_b_use(e, J, TRUE)) return jpr_front_open_b(e, J, k, flags_live, memf);   /* §mem-b */
    g_mem_a_front++;
    e->ro_b = 0u; e->ro_dev = 0u; e->ro_direct = 0u; e->ro_z0m = 0u; e->ro_land = 0u;
    e->ro_nseg = 0; e->ro_nlin = 0;
    je_eflags_save(e);
    ACC_T0(_th);
    if (jpr_ea_head(e, J, TRUE, segs, &nseg) != 0) { g_jlink_place_why = "res-front-open: EA 머리를 못 냈다"; return FALSE; }
    BOOLEAN fast = jit_ac_w_ok(J->w);                           /* 머리는 언제나 (RSI = lin/오프셋) — 꼬리만 AC 폭 6 에서 빠진다 */
    ACC_ADD(g_jit_cyc_acc_head, _th);
    if (nseg > 4) { g_jlink_place_why = "res-front-open: 세그 게이트 자리가 넘친다"; return FALSE; }
    for (int i = 0; i < nseg; i++) e->ro_seg[e->ro_nseg++] = segs[i];
    if (fast) {
        UINT32 ac[4]; int nac = 0;
        UINT32 xs[JLINK_MAX_EXIT + 8u]; int nx = 0;
        jpr_ac_gate(e, J->w, ac, &nac);                    /* §ac-axis — RSI = lin */
        ACC_T0(_tt);
        jit_emit_res_tail_open(e, J->w, xs, &nx);               /* 빠른 길은 떨어진다 */
        ACC_ADD(g_jit_cyc_acc_tail, _tt);
        if (nac + nx > 16) { g_jlink_place_why = "res-front-open: 분기 자리가 넘친다"; return FALSE; }
        for (int i = 0; i < nac;  i++) e->ro_lin[e->ro_nlin++] = ac[i];
        /* §mmio-first — 무장 안 된 열린 꼬리의 첫 출구가 태그 불일치다 (그 뒤 줄 걸침·자기 블록).  중간 구멍이 장치 착지로. */
        e->ro_dev = (UINT8)(jit_dev_first_ok(J->w, TRUE) && nx > 0);
        for (int i = 0; i < nx;   i++) {
            if (e->ro_dev && i == 0) { e->ro_tagx = xs[0]; continue; }
            e->ro_lin[e->ro_nlin++] = xs[i];
        }
    } else {
        e->ro_lin[e->ro_nlin++] = je_jmp_fwd(e);                /* 꼬리 없음 — 머리 폴스루(lin)가 곧장 느린 길 (본문 A 는 죽은 코드) */
    }
    if (!jit_res_proc_ok(J, memf)) { g_jlink_place_why = "res-front-open: proc 자격 밖"; return FALSE; }
    e->ro_fl = *flags_live;
    je_eflags_restore(e);
    e->ro_body = e->len;
    e->ro_open = 1u;
    return !e->overflow;
}
/* join (스텁이 반환 주소에 2 를 더한 자리 R+2 — 느린 길이 RAM 으로 풀렸다 · RSI = 호스트 포인터 · 브래킷은 열려 있다).
 *   창 꼴 재료 쓰기(켬 판): popfq · [R11 ← STRWVAL] · gs 없는 재료 사본 · jmp done (뒤 구멍이 메운다).
 *   그 밖: popfq · jmp 본문 A (창 꼴 옛 착지는 RSI 를 GS 기준으로 먼저). */
static void jpr_join(jit_emit_t *e)
{
    if (e->ro_win && e->ro_mat) {
        je_u8(e, 0x9D);                                             /* popfq */
        if (e->ro_reload) je_load_d(e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);
        (void)jlink_mat_put(e, (const jlink_material_t *)e->ro_mat, FALSE);
        if (e->ro_njoin >= 2u) { jit_strict_die("§mat-hole", "join 자리가 둘을 넘는다"); return; }
        e->ro_jjoin[e->ro_njoin++] = je_jmp_fwd(e);                 /* → done */
        return;
    }
    if (e->ro_win) jit_strict_die("§mat-hole", "재료 없는 창 join — 본문 A(gs)로 돌아갈 수 없다");
    je_u8(e, 0x9D);                                                 /* popfq ; jmp 본문 A (창 아님 — RSI = 호스트 포인터) */
    je_u8(e, 0xE9); je_u32(e, (UINT32)((INT32)e->ro_body - (INT32)(e->len + 4u)));
}
/* 중간 구멍.  들어올 때 e->ro_open — 앞 구멍이 적어 둔 분기들을 `slow:` 에서 잇는다. */
static BOOLEAN jpr_mid(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 memf)
{
    BOOLEAN fl = e->ro_fl != 0u;
    if (!e->ro_open) { g_jlink_place_why = "res-mid: 앞 구멍이 열려 있지 않다"; return FALSE; }
    ACC_T0(_ts);
    e->ro_jdone = g_pmat.split ? JIT_RO_NODONE : je_jmp_fwd(e); /* 빠른 길 → done: (뒤 구멍이 메운다) · 갈라 낸 느린 몫이면 빠른 길은 이미 지났다 */
    if (e->ro_b) {
        /* ══ §w-stub — B 판 착지는 공용 스텁이다.  자리마다 `call [rbp+표]` 뒤에 두 갈래가 붙는다:
         *   R   : `jmp short G` → G: `popfq` → 본문 B (스크래치 위)
         *   R+2 : `popfq ; jmp 본문 A` — join (스텁이 반환 주소에 2 를 더한다: 느린 길이 RAM 으로 풀렸다)
         * 장치 순수 저장(태그 출구)은 플래그 괄호 없이 먼저 (옛 §dev-noflags 와 같은 값): 장치면 `pop rcx ; jmp short B0`,
         *   아니면 스텁이 반환 주소에 3 을 더해 바로 뒤의 일반 자리로 떨어진다 (게스트 ECX 는 아직 스택). */
        const BOOLEAN rmw = (memf & JIT_MEMF_RMW) != 0u;
        const unsigned ix = JIT_SHELL_IX(fl, memf), wi = jit_proc_wi(J->w), pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u;
        const unsigned cpl3 = (g_xlate_mode & JIT_MODE_CPL3) ? 1u : 0u;
        const UINT32 pk = (k & 0xFFFFu) | ((wi * 24u + (unsigned)J->seg * 4u + (rmw ? 2u : 0u) + pe) << 16);
        const BOOLEAN dev = e->ro_dev && jit_dev_direct_ok();
        UINT32 toG[3], toB0 = 0; int nG = 0;
        if (!jit_res_proc_ok(J, memf) || k > 0xFFFFu) { g_jlink_place_why = "res-mid(B): 스텁 자격 밖"; return FALSE; }
        e->ro_direct = 0u;
        if (dev) {
            if (e->ro_land && e->ro_win) {                           /* §win-frag — 창 자리: 착지는 rel32 */
                jit_win_patch(e, e->ro_land);
                e->ro_land = 0u;
            } else
            if (e->ro_land) {                                        /* 뒤집은 꼬리의 rel8 을 여기로 */
                UINT32 d_ = e->len - (e->ro_land + 1u);
                if (d_ > 127u) g_land_fail = TRUE; else e->buf[e->ro_land] = (UINT8)d_;
                e->ro_land = 0u;
            } else
            je_patch_fwd(e, e->ro_tagx);
            if (e->ro_z0m) {                                        /* §z0-merge — 상위 ≠ 0 이면 세그 쪽(일반 착지) */
                ja_hi_part(e, JR_RCX, JR_RSI, JR_RCX);              /* rcx = RSI 상위 << 32 (게이트) */
                je_mov_rr_w(e, 4u, JR_RSI, JR_RSI);
                je_u8(e, 0xE3); je_u8(e, 5u); e->ro_lin[e->ro_nlin++] = je_jmp_fwd(e);
            }
            if (!rmw) {
                je_call_mem_d(e, JR_BASE, JIT_WFSTUB_DISP(WF_NF(wi, cpl3)));
                je_u8(e, 0x59);                                     /* pop rcx (장치 — 본문 B 로) */
                je_u8(e, 0xEB); toB0 = e->len; je_u8(e, 0);         /* jmp short B0 */
            } else {
                je_u8(e, 0x59); je_u8(e, 0x9C);                     /* pop rcx ; pushfq */
                jpr_pk(e, pk);       /* mov r11d, 짐 */
                je_call_mem_d(e, JR_BASE, JIT_WFSTUB_DISP(WF_DEV(wi, cpl3, ix)));
                je_u8(e, 0xEB); toG[nG++] = e->len; je_u8(e, 0);    /* R: jmp short G */
                jpr_join(e);                               /* R+2 */
            }
            e->ro_direct = 1u;                                      /* 뒤 스텁이 KEEP[2] 로 가른다 */
        }
        for (int i = 0; i < e->ro_nlin; i++) je_patch_fwd(e, e->ro_lin[i]);
        if (e->ro_land && e->ro_win) {                               /* §win-frag — 창 자리: 착지는 rel32 */
            jit_win_patch(e, e->ro_land);
            e->ro_land = 0u;
        } else
        if (e->ro_land) {                                            /* 장치 착지가 없는 판: 일반 착지로 */
            UINT32 d_ = e->len - (e->ro_land + 1u);
            if (d_ > 127u) g_land_fail = TRUE; else e->buf[e->ro_land] = (UINT8)d_;
            e->ro_land = 0u;
        } else
        if (e->ro_dev && !dev) je_patch_fwd(e, e->ro_tagx);         /* 직행이 꺼진 판(기록·재생 · dev-stat) — 태그 출구도 일반으로 */
        e->ro_nlin = 0u;
        if (e->ro_z0m) je_mov_rr_w(e, 4u, JR_RSI, JR_RSI);           /* §z0-merge — mov esi,esi (상위의 게이트 값을 지운다) */
        e->ro_z0m = 0u;
        je_u8(e, 0x59); je_u8(e, 0x9C);                             /* pop rcx ; pushfq */
        jpr_pk(e, pk);               /* mov r11d, 짐 */
        je_call_mem_d(e, JR_BASE, JIT_WFSTUB_DISP(WF_GEN(ix)));
        je_u8(e, 0xEB); toG[nG++] = e->len; je_u8(e, 0);            /* R: jmp short G */
        jpr_join(e);                                       /* R+2 */
        for (int q = 0; q < nG; q++) je_patch_fwd8(e, toG[q]);      /* G: */
        je_u8(e, 0x9D);                                             /* popfq */
        if (toB0) je_patch_fwd8(e, toB0);                           /* B0: 본문 B */
        e->ro_win = 0u;
        e->host_stack = 0u;
        e->ro_dev = 0u;
        ACC_ADD(g_jit_cyc_acc_slow, _ts);
        e->homes_live = 1u;
        e->ro_nseg = 0u; e->ro_nlin = 0u;
        e->ro_open = 2u;
        return !e->overflow;
    }
    /* §mmio-first — 태그 불일치 출구의 착지.  장치면: 순수 저장은 KEEP 두 칸(lin · 항목)과 RSI = &scratch 만 세우고 본문 B
     *   로 (proc 없음 — 뒤 proc 이 `leaf_dev_put` 으로 커밋한다) · RMW 는 장치 proc 이 값을 읽고 KEEP 을 적는다.
     *   장치 아니면 일반 착지(아래)로 — B 판이면 `pop rcx`·브래킷을 여기서 이미 했으니 그 «뒤» 에 잇는다. */
    UINT32 jgen = 0, jdev_cont = 0;
    UINT32 nf_mtag = 0, nf_mgen = 0, jdev_nf = 0;
    if (e->ro_dev && e->ro_b && jit_dev_direct_ok() && !(memf & JIT_MEMF_RMW)) {
        /* §dev-noflags — 순수 저장의 장치 착지는 판정·KEEP·RSI 세우기가 전부 플래그 무관이라 브래킷이 필요 없다.  본문 B 는
         *   게스트 플래그 그대로 돌고(읽는 본문도 옳다), 플래그를 잃는 것은 뒤 구멍의 C 콜백 하나 — 그 한 쌍만 남는다.
         *   (옛 모양: 착지 pushf → 판정 → popf → 본문 → pushf → 커밋 → popf = 두 쌍) */
        je_patch_fwd(e, e->ro_tagx);
        jpr_dev_tag_check_nf(e, J->w, TRUE, &nf_mtag, &nf_mgen);
        je_u8(e, 0x59); e->host_stack = 0u;                     /* pop rcx — 게스트 ECX */
        je_store_d(e, JR_RSI, 8, JR_BASE, JIT_PKEEP_DISP(0));   /* KEEP<4>[0] = lin */
        je_store_d(e, JR_RDI, 8, JR_BASE, JIT_PKEEP_DISP(2));   /* KEEP<8>[2] = &항목 (뒤 구멍 → mem_devput) */
        je_movabs(e, JR_RSI, (UINT64)(UINTN)&g_jit_memscratch); /* 본문 B 의 자리 */
        e->ro_direct = 1u;
        jdev_nf = je_jmp_fwd(e);                                /* → 본문 B (브래킷 없이) */
        e->ro_dev = 0u;
    }
    if (e->ro_dev) {
        je_patch_fwd(e, e->ro_tagx);
        if (e->ro_b) { je_u8(e, 0x59); e->host_stack = 0u; je_eflags_save(e); }   /* pop rcx · 브래킷 */
        else e->host_stack = 16u;
        jgen = jpr_dev_tag_check(e, J->w, TRUE);
        BOOLEAN direct = jit_dev_direct_ok();
        if (memf & JIT_MEMF_RMW) {
            if (direct) jpr_dev_direct_get(e, J, TRUE, memf);        /* §dev-direct — 값을 읽고 KEEP[0]·[2] 를 세운다 */
            else        jpr_dev_proc_call(e, J, k, TRUE, fl, memf);
        } else {
            je_store_d(e, JR_RSI, 8, JR_BASE, JIT_PKEEP_DISP(0));   /* KEEP<4>[0] = lin (0 확장 — 꼬리의 lin 은 32 비트 산술) */
            /* KEEP<8>[1] = &항목 (뒤 proc → leaf_dev_put) · 직행이면 KEEP<8>[2] = &항목 (뒤 구멍 → mem_devput) */
            je_store_d(e, JR_RDI, 8, JR_BASE, direct ? JIT_PKEEP_DISP(2) : JIT_PKEEP_DISP(1));
            je_movabs(e, JR_RSI, (UINT64)(UINTN)&g_jit_memscratch);   /* 본문 B 의 자리 */
        }
        e->ro_direct = (UINT8)direct;
        jdev_cont = je_jmp_fwd(e);
        e->ro_dev = 0u;
    }
    if (e->ro_b) {
        /* §mem-b — slow: 는 브래킷이 «안» 열려 있다.  느린 자리(RSI = lin, RCX 는 스택)를 잇고 게스트 ECX 를 되돌린 뒤 연다. */
        for (int i = 0; i < e->ro_nlin; i++) je_patch_fwd(e, e->ro_lin[i]);
        e->ro_nlin = 0u;
        if (nf_mtag) { je_patch_fwd(e, nf_mtag); je_patch_fwd(e, nf_mgen); }   /* §dev-noflags — 장치 아님 → 일반 착지 */
        je_u8(e, 0x59);                                         /* pop rcx */
        e->host_stack = 0u;
        je_eflags_save(e);
        if (jgen) { je_patch_fwd(e, jgen); jgen = 0; }
    } else
    e->host_stack = 16u;                                        /* slow: — 앞 구멍의 브래킷이 아직 열려 있다 */
    if (e->ro_nseg) {
        UINT32 over = je_jmp_fwd(e);                            /* lin 분기들은 착지를 건너뛴다 */
        for (int i = 0; i < e->ro_nseg; i++) je_patch_fwd(e, e->ro_seg[i]);
        je_alu_rm(e, JALU_ADD, 4, JR_RSI, JR_BASE,              /* 착지: 오프셋 → lin (§proc, ea_segtrans 의 base) */
                  (int)offsetof(jit_cpu_t, seg) + (int)J->seg * (int)sizeof(vm_seg_t) + (int)offsetof(vm_seg_t, base));
        je_patch_fwd(e, over);
    }
    for (int i = 0; i < e->ro_nlin; i++) je_patch_fwd(e, e->ro_lin[i]);
    if (jgen) je_patch_fwd(e, jgen);                            /* A 판 — 장치 아님 → 일반 착지 (브래킷은 앞 구멍이 연 그대로) */
    {
        unsigned pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u;
        UINT8 *pr = jit_proc_addr_mem_put_front(jit_proc_wi(J->w), J->seg, (memf & JIT_MEMF_RMW) ? 1u : 0u, pe);
        je_u8(e, 0xBF); je_u32(e, k);                            /* mov edi, k */
        je_movabs(e, JR_R11, (UINT64)(UINTN)pr);                 /* r11 = proc (축: w·seg·rmw·pe) */
        je_call_mem_d(e, JR_BASE, JIT_PROCSHELL_DISP(JIT_SHELL_IX(fl, memf)));
        /* join (RDI ≠ 0 · RSI = 호스트 포인터) → 브래킷 닫고 본문 A 로.  아니면 브래킷 닫고 본문 B 로 떨어진다. */
        je_test_rr(e, 4, JR_RDI, JR_RDI);
        {   UINT32 cont = je_jcc_fwd(e, 0x4);                    /* jz cont */
            je_eflags_restore(e);
            je_u8(e, 0xE9); je_u32(e, (UINT32)((INT32)e->ro_body - (INT32)(e->len + 4u)));   /* jmp 본문 A (뒤로) */
            je_patch_fwd(e, cont);
            e->host_stack = 16u; }
        if (jdev_cont) je_patch_fwd(e, jdev_cont);              /* 장치 착지 → 브래킷 닫고 본문 B */
        je_eflags_restore(e);
        if (jdev_nf) je_patch_fwd(e, jdev_nf);                  /* §dev-noflags — 브래킷 없이 온 장치 착지 → 본문 B */
    }
    ACC_ADD(g_jit_cyc_acc_slow, _ts);
    e->homes_live = 1u;
    e->ro_nseg = 0u; e->ro_nlin = 0u;
    e->ro_open = 2u;                                            /* 2 = 중간까지 놓였다 — 뒤 구멍이 닫는다 */
    return !e->overflow;
}
/* 뒤 구멍.  값 ← 스크래치, 커밋(proc: `mem_put_back` · 옛: 뒤 스텁) ; done: */
static BOOLEAN jpr_end(jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 *flags_live, BOOLEAN defer, UINT8 memf)
{
    if (e->ro_open != 2u) { g_jlink_place_why = "res-end: 중간 구멍이 놓이지 않았다"; return FALSE; }
    ACC_T0(_tb);
    if (e->ro_b) {
        /* §w-stub — `pushfq ; mov r11d, 짐 ; call [rbp+표] ; popfq` — 스텁이 스크래치에서 값을 읽고 직행(KEEP[2]) 또는 셸로. */
        const unsigned ix = JIT_SHELL_IX(*flags_live, memf), wi = jit_proc_wi(J->w), pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u;
        const UINT32 pk = (k & 0xFFFFu) | ((wi * 24u + (unsigned)J->seg * 4u + (defer ? 2u : 0u) + pe) << 16);
        je_u8(e, 0x9C);                                          /* pushfq */
        jpr_pk(e, pk);            /* mov r11d, 짐 */
        je_call_mem_d(e, JR_BASE, JIT_WBSTUB_DISP(WB_IX(wi, ix, e->ro_direct ? 1u : 0u)));
        je_u8(e, 0x9D);                                          /* popfq */
        e->ro_direct = 0u;
    } else {
    je_eflags_save(e);
    {
        unsigned pe = (g_xlate_mode & JIT_MODE_PE) ? 1u : 0u;
        UINT8 *pr = jit_proc_addr_mem_put_back(jit_proc_wi(J->w), J->seg, defer ? 1u : 0u, pe);
        je_movabs(e, JR_RSI, (UINT64)(UINTN)&g_jit_memscratch);
        if (J->w == 8u)      je_load_d(e, JR_RSI, 8, JR_RSI, 0);  /* rsi = [scratch] 64 (cmpxchg8b m64) */
        else if (J->w == 4u) je_mov_rm0(e, 4, JR_RSI);           /* esi = [scratch] (본문 B 가 썼다) */
        else                 je_movx_rm0(e, JR_RSI, J->w, 4, FALSE);
        UINT32 jgen = 0, jover = 0;
        if (e->ro_direct) {
            /* §dev-direct — 이 접근이 장치 직행 착지를 탔으면 KEEP<8>[2] ≠ 0 (일반 앞 proc 은 0 을 적는다) */
            je_load_d(e, JR_R11, 8, JR_BASE, JIT_PKEEP_DISP(2));
            je_test_rr(e, 8, JR_R11, JR_R11);
            jgen = je_jcc_fwd(e, 0x4);                           /* jz → 일반 */
            je_movabs(e, JR_R11, (UINT64)(UINTN)jit_dev_thunk_put(jit_proc_wi(J->w), (memf & JIT_MEMF_NOVAR) ? 1u : 0u));
            je_call_reg(e, JR_R11);                              /* RSI = 값 */
            /* §smc-guard — 자기 수정은 소프트 폴트: 직행이 도는 블록을 덮었으면 곧장 떠난다 (WB 스텁과 같은 규약 · 지연판은 뒤가 본다).
             *   A 판(#AC 판)만 여기 오고 드물다. */
            if (!defer) {
                je_movabs(e, JR_R11, (UINT64)(UINTN)&g_selfmod_hit);
                je_u8(e, 0x41); je_u8(e, 0x80); je_u8(e, 0x3B); je_u8(e, 0x00);   /* cmp byte [r11], 0 — 괄호 안이라 플래그는 죽어 있다 */
                UINT32 ok_ = je_jcc_fwd(e, 0x4);                 /* je → 이어 간다 */
                const UINT8 hs_ = e->host_stack;                 /* 떠나는 갈래 — 이어지는 방출의 괄호 상태는 그대로 */
                je_eflags_restore(e);
                if (*flags_live) je_flags_merge(e, JIT_RFLAGS_DISP);   /* 셸의 bail 과 같은 규칙 — 죽은 판은 파일이 정본 */
                je_exit_value(e, k);                             /* mov esi, k */
                je_exit_to_c(e, TRUE);
                e->host_stack = hs_;
                je_patch_fwd(e, ok_);
            }
            jover = je_jmp_fwd(e);
            je_patch_fwd(e, jgen);
            e->ro_direct = 0u;
        }
        je_u8(e, 0xBF); je_u32(e, k);                            /* mov edi, k */
        je_movabs(e, JR_R11, (UINT64)(UINTN)pr);
        je_call_mem_d(e, JR_BASE, JIT_PROCSHELL_DISP(JIT_SHELL_IX(*flags_live, memf)));
        if (jover) je_patch_fwd(e, jover);
    }
    je_eflags_restore(e);
    }
    if (e->ro_jdone != JIT_RO_NODONE) je_patch_fwd(e, e->ro_jdone);   /* done: (자기 블록 쓰기는 보호 페이지라 느린 길에서 본다 — §smc-guard) */
    for (unsigned q_ = 0; q_ < e->ro_njoin; q_++) je_patch_fwd(e, e->ro_jjoin[q_]);   /* §mat-hole — 창 join 의 재료 사본 → done */
    e->ro_njoin = 0u;
    e->homes_live = 1u;
    e->ro_open = 0u;
    ACC_ADD(g_jit_cyc_acc_back, _tb);
    return !e->overflow;
}
