/* ══ ★§stub2 — 메모리 접근 스텁 (docs/cpu/DESIGN-STUB2.md) ═══════════════════════════════════════════════════════════════
 *
 * 노브 없음 — 스텁 페이지를 구웠으면 (창 = 링 0 VM) 읽기 · 쓰기 · RMW · 바꿔 끼우기 · 비평탄 게이트 · proc · §inl 이 다 켜진다 (`jit_stub_on`).
 *
 * 자리:   읽기  `lea esi,EA ; call S_RD ; <재료의 r11 폼>`          (스텁 = `movzx r11d, gs:[rsi] ; ret`)
 *         쓰기  `lea esi,EA ; <재료의 r11 폼> ; call S_WR`          (스텁 = `mov gs:[rsi], r11 ; ret`)
 *         RMW   `lea esi,EA ; call S_RF ; <r11 폼> ; call S_RB`     (앞 = 읽기 + 같은 값 되쓰기 — 쓰기 권한 폴트를 계산 «전» 에)
 * 스텁 몸의 빠른 길은 분기 0.  느린 길은 폴트 — VM #PF 처리기(`jit_stub2_fault`)가 짐을 R11 에 세우고 RIP 를 «느린 짝» 으로 돌린다.
 * 짝은 반환 주소를 vcpu 칸으로 옮긴 뒤 착지와 같은 `pushfq ; call [기존 RDSTUB/WF/WB] ; popfq` 를 돈다 — 셸의 bail 되감기가 그대로 옳다.
 * 자리 표 (`g_sts` → 블록 트레일러): 반환 주소 오프셋 → k · 셸 색인 · 종류 — 재배치(call rel32)와 폴트 조회가 같이 쓴다.
 * ★게스트 RAM 을 쓰는 스레드는 vCPU 하나다 (DESIGN-STUB2 §5-2) — RMW 앞의 되쓰기 탐침의 전제.
 * ★§inl (비트 7) — 평범한 읽기·쓰기 자리는 `call` 대신 창 스텁 몸을 자리에 낸다 (FLAT · Z0/ZD 데이터 세그만 — 게이트도 자리에):
 *   `lea esi,EA ; [push rcx ; 하한 게이트 ; pop rcx] ; gs: mov r11d,[rsi+0]` — 접근은 늘 5 B 이상 (`[rsi+0]`) 이라 바꿔 끼우기가 그
 *   자리에 `call 비창스텁` 을 덮어쓴다.  폴트는 처리기가 RIP 로 자리 표를 찾아 «그 자리가 창 스텁을 불렀다» 로 바꿔 같은 짝으로 간다
 *   (`jit_stub2_fault`).  자리 표의 `off` 는 접근 «끝» (바꿔 낀 `call` 의 반환 주소와 같다) · `il` = 접근 길이 (0 = call 자리). */
enum { ST_RD = 0, ST_WR = 1, ST_RF = 2, ST_RB = 3, ST_NKIND = 4 };
#define STUB2_SLOT  32u                               /* 창 스텁 한 칸 (폴트 RIP → 칸 번호) */
#define STUB2_TWIN  256u                              /* 느린 짝 한 칸 */
typedef struct __attribute__((packed)) {
    UINT16 off;                                       /* 반환 주소 = call 다음 (블록 코드 상대) */
    UINT16 k;                                         /* 명령 색인 */
    UINT8  ix, ixb;                                   /* 앞 · 뒤(WB) 셸 색인 (`JIT_SHELL_IX`) */
    UINT8  kw;                                        /* 종류 << 2 | 폭 색인 (0·1·2 = 1·2·4 B) */
    UINT8  fl;                                        /* 0 장치 우선(읽기) · 1 defer · 2..3 세그(ES·SS·DS = 0..2) · 4 CPL3 */
    UINT8  il;                                        /* §inl — 인라인 접근의 길이 (5·6) · 0 = `call` 자리 */
    UINT8  nw;                                        /* 비트 0: 창 없는 블록의 자리 — 처음부터 비창 스텁 (되돌리기도 비창으로) ·
                                                       *   비트 1 (§zdw): 게이트 (ZD) 자리인데 창 판은 게이트 없음 — 창 표적은 게이트 없는 창 스텁 ·
                                                       *   비창 표적은 게이트를 «하는» 비창 스텁 (인라인이어도 pgnw 아님) */
} jit_stssite_t;
_Static_assert(sizeof(jit_stssite_t) == 10u, "jit_stssite_t 10 B");
/* kw = 폭 색인 | 종류 << 2 | 게이트 모양 << 4 (0 일반 · 1 Z0 · 2 ZD) | 게이트 스텁 << 6 · fl = 장치 우선 | defer << 1 | 세그 << 2 (3 비트) | CPL3 << 5 | PE << 6 */
#define KW_WL(kw)    ((unsigned)(kw) & 3u)
#define KW_KIND(kw)  (((unsigned)(kw) >> 2) & 3u)
#define KW_SHAPE(kw) (((unsigned)(kw) >> 4) & 3u)
#define KW_G(kw)     (((unsigned)(kw) >> 6) & 1u)
#define KW_STK(kw)   (((unsigned)(kw) >> 7) & 1u)   /* 게이트 스텁이 SP 폭 접기도 한다 (비평탄 블록의 스택 접근) */
#define FL_SEG(fl)   (((unsigned)(fl) >> 2) & 7u)
#define FL_C3(fl)    (((unsigned)(fl) >> 5) & 1u)
#define FL_PE(fl)    (((unsigned)(fl) >> 6) & 1u)
#define FL_SPC(fl)   (((unsigned)(fl) >> 7) & 1u)   /* §stk-commit — 스텁이 SP 커밋까지 (RD = POP +w · WR = PUSH −w, SS.D 로 접는다) */
static UINT8   *g_stub_base;                          /* 창 스텁 12 칸 · 그 뒤 짝 12 칸 */
static UINT8   *g_stub_win[ST_NKIND][3], *g_stub_twin[ST_NKIND][3];
static jit_stssite_t g_sts[JIT_STS_MAX];
static jit_stssite_t *g_sts_cur = g_sts;              /* §stkproc — proc 을 굽는 동안은 proc 의 표로 (번역 중 블록의 표를 안 섞는다) */
static unsigned      g_sts_cap = JIT_STS_MAX;
/* ★§stkproc (2026-10-14) — 스택 proc 은 «인라인» 접근으로 굽는다 (스텁 판이 아니다): proc 은 공용이라 안을 고치지 않는다 —
 *   창 판·비창 판 두 벌을 굽고, 창 판 안의 인라인 창 자리에서 우리 사정 폴트가 나면 블록이 부른 자리의 `call rel32` 를
 *   비창 판으로 바꿔 낀다 (`jit_stkproc_win_fault`).  k 는 표지(`JIT_K_RT`) — bail 이면 C 가 블록의 proc 호출 자리 표에서
 *   찾는다 (§prc-k).  proc 의 bail 은 깊이를 안 센다 (§exit-rsp). */
typedef struct { UINT8 *lo, *hi, *win, *nw; } stub2_proc_t;
#define STUB2_NPROC_MAX 8192u
static stub2_proc_t  g_stub_proc[STUB2_NPROC_MAX];
static unsigned      g_stub_nproc;
/* 주소 p 를 품은 proc 판의 첨자 (−1 = 없다).  ★표는 lo 로 정렬돼 있다 — proc 영역은 굽는 순서대로 앞으로만 자란다 (`jit_stkproc_bake1`). */
static int stub2_proc_at(const UINT8 *p)
{
    unsigned lo = 0, hi = g_stub_nproc;
    while (lo < hi) { const unsigned m = (lo + hi) >> 1; if (g_stub_proc[m].lo <= p) lo = m + 1u; else hi = m; }
    return (lo && p < g_stub_proc[lo - 1u].hi) ? (int)lo - 1 : -1;
}
UINT64 g_stub_ppatched;
static UINT8   *g_stub_gwc[2][3], *g_stub_gnwc[2][3][2][2][2], *g_stub_twinc[2][3];   /* §stk-commit — RD·WR × 폭 (SS · 일반 모양 · SP 접기) */
static UINT8   *g_stub_gw[3][3][6][3][2], *g_stub_gnw[3][3][6][3][2][2][2][2];   /* 게이트 창 스텁 (RD·WR·RF × 폭 × 세그 × 모양) · 그 비창 판 (× CPL3 × novar × SMC) */
static UINT64 g_stub_isites, g_stub_ifault, g_stub_ipatch, g_stub_iundo;   /* §inl — 자리 · 폴트 · 바꿔 끼움 · 되돌림 */
UINT64 g_stub_skip0[5];   /* 형태 미달의 갈래 */
UINT64 g_stub_sites[ST_NKIND], g_stub_skip[8], g_stub_faults[ST_NKIND], g_stub_badsite, g_stub_why[16], g_stub_slowin[ST_NKIND], g_stub_patched, g_stub_smcexit, g_stub_why_slow[6], g_stub_gsites, g_stub_pl_full, g_stub_undone, g_stub_smcup, g_stub_zsites;   /* zsites = §zdw (게이트 없는 창 판) */

/* 스텁 판이 섰나 — 스텁 페이지를 구웠다 (창 = 링 0 VM).  §stub-a — A 판도 proc 을 쓴다 (굽기가 번역 안이라 `g_je_no_bmi2` 가 VEX 를 막는다). */
static BOOLEAN jit_stub_on(void) { return g_stub_base != (UINT8 *)0; }

/* 재료 `op …[rsi]…` → `op …r11…`.  ModRM mod 00·rm 110([rsi], 변위·SIB 없음) → mod 11·rm 011 + REX.B.  못 바꾸면 FALSE (인라인 그대로). */
static BOOLEAN stub_op_ok(unsigned op, unsigned reg)
{
    if (op < 0x40u) return (op & 7u) < 4u;                                        /* ALU r/m 폼 */
    switch (op) {
    case 0x84: case 0x85: case 0x86: case 0x87: case 0x88: case 0x89: case 0x8A: case 0x8B:
    case 0x80: case 0x81: case 0x83: case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3:
    case 0xF6: case 0xF7: case 0x69: case 0x6B:
        return TRUE;
    case 0xC6: case 0xC7: return reg == 0u;
    case 0xFE: case 0xFF: return reg <= 1u;                                         /* inc · dec 만 (FF /2~/6 은 분기·push) */
    }
    if (op >= 0x140u && op <= 0x14Fu) return TRUE;                                  /* cmovcc */
    if (op >= 0x190u && op <= 0x19Fu) return TRUE;                                  /* setcc */
    switch (op) {
    case 0x1AF: case 0x1B6: case 0x1B7: case 0x1BE: case 0x1BF: case 0x1A4: case 0x1A5: case 0x1AC: case 0x1AD:
    case 0x1BC: case 0x1BD: case 0x1B0: case 0x1B1: case 0x1C0: case 0x1C1:
        return TRUE;
    case 0x1BA: return reg >= 4u;                                                   /* bt/bts/btr/btc imm (레지스터 폼은 비트 위치가 피연산자를 넘어 다른 주소를 짚는다 — 안 바꾼다) */
    }
    return FALSE;
}
static BOOLEAN stub_reg_is_byte(unsigned op)
{
    if (op < 0x40u) return (op & 7u) == 0u || (op & 7u) == 2u;
    return op == 0x84u || op == 0x86u || op == 0x88u || op == 0x8Au || op == 0x1B0u || op == 0x1C0u;
}
static BOOLEAN stub_reg_is_reg(unsigned op)
{
    if (op < 0x40u) return (op & 7u) < 4u;
    if (op >= 0x84u && op <= 0x8Bu) return TRUE;
    if (op == 0x69u || op == 0x6Bu) return TRUE;
    if (op >= 0x140u && op <= 0x14Fu) return TRUE;
    switch (op) { case 0x1AF: case 0x1B6: case 0x1B7: case 0x1BE: case 0x1BF: case 0x1A4: case 0x1A5: case 0x1AC: case 0x1AD:
                  case 0x1BC: case 0x1BD: case 0x1B0: case 0x1B1: case 0x1C0: case 0x1C1: return TRUE; }
    return FALSE;
}
/* 재료의 r11 꼴 (첫 명령의 `[rsi]` → r11 · REX.B) — 바이트에서 만든다 */
static BOOLEAN jit_mat_r11_make(const jlink_material_t *m, jlink_material_t *o)
{
    const UINT8 *b = m->b;
    const unsigned n = m->len;
    unsigned i = 0, pe, rexat = 0xFFu, opat, mat, op, reg, q, sh;
    UINT8 rex = 0;
    while (i < n && (b[i] == 0x66u || b[i] == 0xF2u || b[i] == 0xF3u)) i++;
    if (i >= n) return FALSE;
    if (b[i] == 0xF0u || b[i] == 0x67u || b[i] == 0x26u || b[i] == 0x2Eu || b[i] == 0x36u || b[i] == 0x3Eu || b[i] == 0x64u || b[i] == 0x65u) return FALSE;
    pe = i;
    if ((b[i] & 0xF0u) == 0x40u) { rex = b[i]; rexat = i; i++; }
    if (i >= n || b[i] == 0xC4u || b[i] == 0xC5u || b[i] == 0x62u) return FALSE;
    opat = i;
    if (b[i] == 0x0Fu) { if (i + 2u >= n || b[i + 1] == 0x38u || b[i + 1] == 0x3Au) return FALSE; op = 0x100u | b[i + 1]; i += 2u; }
    else { op = b[i]; i++; }
    if (i >= n) return FALSE;
    mat = i;
    if ((b[mat] & 0xC0u) != 0u || (b[mat] & 7u) != 6u) return FALSE;              /* [rsi] 만 */
    reg = (b[mat] >> 3) & 7u;
    if (!stub_op_ok(op, reg)) return FALSE;
    if (rexat == 0xFFu && reg >= 4u && stub_reg_is_byte(op)) return FALSE;        /* AH~BH 는 REX 와 같이 못 쓴다 */
    if ((rex & 4u) && reg == 3u && stub_reg_is_reg(op) && !(op >= 0x88u && op <= 0x8Bu)) return FALSE;   /* R11 이 다른 피연산자 (mov 는 항등) */
    sh = (rexat == 0xFFu) ? 1u : 0u;
    if (n + sh > JLINK_MAT_MAX) return FALSE;
    __builtin_memset(o, 0, sizeof *o); o->gs = JIT_WSEG;
    for (q = 0; q < pe; q++) o->b[q] = b[q];
    o->b[pe] = (UINT8)((rex ? rex : 0x40u) | 0x01u);                               /* REX.B (rm = r11) */
    for (q = opat; q < mat; q++) o->b[q + sh] = b[q];
    o->b[mat + sh] = (UINT8)(0xC0u | (reg << 3) | 3u);
    for (q = mat + 1u; q < n; q++) o->b[q + sh] = b[q];
    o->len = (UINT8)(n + sh);
    o->nsite = m->nsite;
    for (q = 0; q < m->nsite; q++) { o->site[q] = m->site[q]; if (o->site[q].off >= pe) o->site[q].off = (UINT8)(o->site[q].off + sh); }
    return TRUE;
}

/* r11 꼴 — 정적 재료면 미리 만든 것, 아니면 `tmp` 에 만든다.  NULL = r11 꼴이 없다 */
static const jlink_material_t *jit_mat_r11(const jlink_material_t *m, jlink_material_t *tmp)
{
    if (m->r11p) return m->r11p;
    if (m->r11no) return (const jlink_material_t *)0;
    return jit_mat_r11_make(m, tmp) ? tmp : (const jlink_material_t *)0;
}
/* 정적 재료를 맺는다 — r11 꼴을 `r` 에 미리 만들어 둔다 (`jem_<파일>_mat_init`) */
static void jmat_seal(jlink_material_t *m, jlink_material_t *r)
{
    if (jit_mat_r11_make(m, r)) m->r11p = r; else m->r11no = 1u;
}
/* 쓰기 재료의 r11 폼이 항등(`mov r11, r11` — 손 레시피의 값이 이미 R11)인가 */
static BOOLEAN stub_mat_is_r11_ident(const jlink_material_t *o, unsigned wl)
{
    static const UINT8 b1[3] = { 0x45, 0x88, 0xDB }, b2[4] = { 0x66, 0x45, 0x89, 0xDB }, b4[3] = { 0x45, 0x89, 0xDB };
    const UINT8 *p = wl == 0u ? b1 : wl == 1u ? b2 : b4; const unsigned n = wl == 1u ? 4u : 3u;
    return o->len == n && o->nsite == 0u && !__builtin_memcmp(o->b, p, n);
}
static UINT64 jit_stub_wr_sites(void) { return g_stub_sites[ST_WR]; }
/* JIT_STATS=fire 판의 띄엄띄엄 보고 (캠페인은 kill -9 — atexit 보고 대신) — 블록 배치가 부른다 · 자리 수가 1024 를 넘어설 때마다 */
static void jit_stub_fire_report(void)
{
    static UINT64 last;
    const UINT64 n = (g_stub_sites[0] + g_stub_sites[1] + g_stub_sites[2] + g_stub_sites[3]) >> 10;
    if (n == last) return;
    last = n;
    serial_printf("[jit] §stub2 자리: RD %lu WR %lu RF %lu RB %lu · 폴트 RD %lu WR %lu RF %lu RB %lu · 안 탄 것 %lu/%lu/%lu/%lu/%lu/%lu\n",
                      g_stub_sites[0], g_stub_sites[1], g_stub_sites[2], g_stub_sites[3],
                      g_stub_faults[0], g_stub_faults[1], g_stub_faults[2], g_stub_faults[3],
                      g_stub_skip[0], g_stub_skip[1], g_stub_skip[2], g_stub_skip[3], g_stub_skip[4], g_stub_skip[5]);
        serial_printf("[jit] §stub2 게이트 자리 %lu (§zdw 게이트 없는 창 판 %lu) · 스택 비평탄 거름 %lu · 형태 미달: 그 밖 축 %lu · 폭·꼴 %lu · proc %lu\n",
                      g_stub_gsites, g_stub_zsites, g_stub_skip[6], g_stub_skip0[2], g_stub_skip0[3], g_stub_skip0[4]);
        serial_printf("[jit] §stub2 폴트 갈래: 채움 %lu · 게스트 %lu · 우리(장치 %lu 코드쓰기 %lu 프레임 %lu 큰페이지 %lu 백킹 %lu) · 바꿔 낀 자리 %lu (되돌림 %lu · SMC 로 %lu · 목록 넘침 %lu) · 느린 입구 RD %lu WR %lu RF %lu RB %lu · 인라인(자리 %lu 폴트 %lu 바꿔 낌 %lu 되돌림 %lu)\n",
                      g_stub_why[0], g_stub_why[1], g_stub_why[8], g_stub_why[9], g_stub_why[10], g_stub_why[11], g_stub_why[12],
                      g_stub_patched, g_stub_undone, g_stub_smcup, g_stub_pl_full, g_stub_slowin[0], g_stub_slowin[1], g_stub_slowin[2], g_stub_slowin[3],
                      g_stub_isites, g_stub_ifault, g_stub_ipatch, g_stub_iundo);
}
static UINT8 jit_stub_flbits(UINT8 seg)
{ return (UINT8)(((unsigned)seg & 7u) << 2 | ((g_xlate_mode & JIT_MODE_CPL3) ? 32u : 0u) | ((g_xlate_mode & JIT_MODE_PE) ? 64u : 0u)); }
static BOOLEAN jit_stub_stkfold(const jea_t *J) { return J->a32 == JEA_A32_STACK && !JIT_IS_SS32B0(g_xlate_mode); }

/* 스텁 판의 블록·자리 조건 — 착지 상태(굽기의 `g_land_far` · 착지 칸)와 무관하다: 스텁 자리는 착지를 안 쓴다.  (창 꼴 앞 구멍의
 *   `jit_win_frag_on` · `jit_win_np_ok` 은 착지 칸까지 본다 — 그걸 쓰면 되감은 명령의 스텁까지 꺼진다.) */
static BOOLEAN jit_stub_frag_on(void)
{
    return g_win_on && !g_mem_stat && !JIT_HAS_AC(g_xlate_mode) && !g_load_native_off && !g_jit_store_native_off;
}
static BOOLEAN jit_stub_flat(const jea_t *J)
{
    return JIT_IS_FLAT(g_xlate_mode) && (J->seg == VM_SEG_ES || J->seg == VM_SEG_SS || J->seg == VM_SEG_DS);
}
/* 이 접근이 스텁 판을 타나 — 창 FLAT 자리 · 폭 1/2/4 · 재료가 그 폭을 그 종류로 덮는다 (`wfa`) · 재료를 r11 폼으로 바꿀 수 있다 */
static BOOLEAN jit_stub_ok(const jit_emit_t *e, const jea_t *J, UINT32 k, UINT8 memf, UINT8 wfa, const jlink_material_t *m,
                           jlink_material_t *tmp, const jlink_material_t **o)
{
    const BOOLEAN wr = (memf & (JIT_MEMF_STORE | JIT_MEMF_RMW)) != 0u, rmw = (memf & JIT_MEMF_RMW) != 0u;
    const UINT8 need = rmw ? (JE_WFA_RD | JE_WFA_WR) : wr ? JE_WFA_WR : JE_WFA_RD;
    if (!jit_stub_on()) return FALSE;
    if (!jit_stub_frag_on() || !jit_mem_b_form_ok(e, J, wr) || !jit_res_proc_ok(J, memf)) {   /* §stub-a — A 판도 */
        g_stub_skip[0]++;
        g_stub_skip0[!jit_stub_frag_on() ? 2 : !jit_mem_b_form_ok(e, J, wr) ? 3 : 4]++;   /* (빈 칸) · (빈 칸) · 그 밖 축 · 폭·꼴 · proc */
        return FALSE; }
    if (!jit_stub_flat(J)) {
        if (jit_stub_stkfold(J) && J->add)                     { g_stub_skip[6]++; return FALSE; }   /* SP 폭 접기는 스텁이 (덧셈 레지스터가 있으면 순서가 갈린다) */
        if (J->seg >= 6u)                                      { g_stub_skip[1]++; return FALSE; }
    }
    if (J->w != 1u && J->w != 2u && J->w != 4u)                { g_stub_skip[2]++; return FALSE; }
    if (k > JIT_MAX_INSN)                                      { g_stub_skip[3]++; return FALSE; }
    if ((wfa & 0xFu) != J->w || (wfa & need) != need)          { g_stub_skip[4]++; return FALSE; }
    if (!(*o = jit_mat_r11(m, tmp)))                           { g_stub_skip[5]++; return FALSE; }
    return TRUE;
}
/* §inl — 인라인 접근 바이트 (`[rsi+0]` — 바꿔 끼우기가 `call rel32` 5 B 를 덮어쓸 자리).  값 = R11 (스텁과 같은 규약).  → 길이 5·6 */
static unsigned stub_inl_bytes(UINT8 *b, unsigned kind, unsigned wl)
{
    static const UINT8 rd[3][6] = { { JIT_WSEG, 0x44, 0x0F, 0xB6, 0x5E, 0x00 }, { JIT_WSEG, 0x44, 0x0F, 0xB7, 0x5E, 0x00 }, { JIT_WSEG, 0x44, 0x8B, 0x5E, 0x00 } };
    static const UINT8 wr[3][6] = { { JIT_WSEG, 0x44, 0x88, 0x5E, 0x00 }, { 0x66, JIT_WSEG, 0x44, 0x89, 0x5E, 0x00 }, { JIT_WSEG, 0x44, 0x89, 0x5E, 0x00 } };
    static const UINT8 nrd[3] = { 6u, 6u, 5u }, nwr[3] = { 5u, 6u, 5u };
    const unsigned n = (kind == ST_RD) ? nrd[wl] : nwr[wl];
    __builtin_memcpy(b, (kind == ST_RD) ? rd[wl] : wr[wl], n);
    return n;
}
/* 인라인 자리의 게이트 — EA 머리 «바로 뒤» (쓰기는 재료 «앞»): [push rcx ; 하한 게이트 ; RSI = lin | 게이트 << 32 ; pop rcx].
 *   게이트 창 스텁의 몸 그대로.  명령 안에서 산 것은 RSI(주소)뿐이다 — 쓰기 값은 그 뒤에 재료가 R11 에 싣는다. */
/* ══ §blk-acc — 블록 자리 메모리 읽기 (스텁/인라인) — 축(폭 · 게이트 부류 · 인라인)마다 특수화한 함수 표 ══
 *   EA 머리 (집에서 RSI) → [Z0/ZD 게이트 → RSI 상위] → 인라인 gs 접근 | `call` 스텁 (자리 표 한 줄) → r11 꼴 재료.
 *   축 밖(계측 노브 · r11 꼴로 안 바뀌는 재료)은 레시피 (`jf_mat_hole_x` 의 나머지). */
enum { JBA_FLAT = 0, JBA_GATE, JBA_Z0, JBA_ZD, JBA_V86, JBA_S32 };
/* jem 생성 방출 함수 (emit/ 의 .jem → build/jem_*.inc).  레시피 잎 (jem_res.inc) 은 jit.c 의 레시피 코드 앞에서 include 된다. */
#include "jem_mem.inc"

static const UINT8 *stub2_win_target(const jit_stssite_t *s);
/* 블록 배치 — 자리의 rel32 를 스텁으로 (코드가 자리를 잡은 뒤) */
static void jit_sts_relocate(UINT8 *code, unsigned n)
{
    for (unsigned q = 0; q < n; q++) {
        jit_stssite_t *s = &g_sts[q];
        UINT8 *ret = code + s->off;                                               /* 자리 오프셋 = 블록 기준 (§9.18) */
        if (s->il) continue;                                                      /* §inl — 인라인 자리는 rel32 가 없다 */
        const UINT8 *tgt = stub2_win_target(s);                                   /* 창 스텁 · 창 없는 블록이면 비창 스텁 */
        const INT64 rel = (INT64)(UINTN)tgt - (INT64)(UINTN)ret;
        if (rel != (INT64)(INT32)rel) {
            serial_printf("[jit] ★§stub2 자리 목표 %p — 종류 %u 폭 %u · 게이트 %u 모양 %u 스택 %u · 세그 %u · SP 접기 %u · 비창 %u · %a 판\n", tgt,
                          (UINT64)KW_KIND(s->kw), (UINT64)KW_WL(s->kw), (UINT64)KW_G(s->kw), (UINT64)KW_SHAPE(s->kw), (UINT64)KW_STK(s->kw),
                          (UINT64)FL_SEG(s->fl), (UINT64)FL_SPC(s->fl), (UINT64)s->nw, (UINT64)(UINTN)(g_mem_b ? "B" : "A"));
            jit_strict_die("§stub2", "스텁이 call rel32 거리 밖이다");
        }
        __builtin_memcpy(ret - 4, &(INT32){ (INT32)rel }, 4);
    }
}
/* 트레일러의 자리 표 — 링크 트레일러 «뒤» : [UINT16 n][UINT16 pad][jit_stssite_t × n] (노브가 켜진 판만) */
static const jit_stssite_t *jit_block_sts(const jit_block_t *b, unsigned *n)
{
    const UINT8 *p = (const UINT8 *)(const void *)jit_block_link(b) + sizeof(jit_link_t);
    *n = *(const UINT16 *)(const void *)p;
    return (const jit_stssite_t *)(const void *)(p + 4);
}

/* ══ 스텁·짝 굽기 — 아레나 예약의 상주 영역 (cap + 64 KB) ══
 *   [0, 512)      창 스텁 12 (종류 × 폭)                  — 빠른 길 분기 0 · 폴트 RIP → 칸 번호
 *   [589824, …)   비창 스텁 (종류 × 폭 × CPL3 × novar × MMIO/SMC) · 게이트 비창 스텁은 655360 부터 — 우리 사정 폴트가 자리의 `call` 대상을 이것으로 바꿔 낀다 (TLB 판정)
 *   [13312, 15104) 느린 입구 12 (종류 × 폭) · 자기 수정 이탈               — 비창 스텁의 미스: C 가 반환 주소로 자리 표를 찾아 짐을 세운다
 *   [15360, 18432) 느린 짝 12 (종류 × 폭)                 — 기존 RDSTUB / WF / WB 를 부른다 */
#define STUB2_NW_OFF    589824u                        /* 비창 스텁 96 칸 (종류 × 폭 × CPL3 × novar × SMC) */
#define STUB2_NW_SLOT   384u
#define STUB2_SLOW_OFF  13312u
#define STUB2_SLOW_SLOT 128u
#define STUB2_TWIN_OFF  15360u
#define STUB2_GW_OFF    32768u                         /* 게이트 창 스텁 324 칸 (RD·WR·RF × 폭 3 × 세그 6 × 모양 3 × SP 접기 2) */
#define STUB2_GW_SLOT   128u
#define STUB2_GNW_OFF   655360u                        /* 게이트 비창 스텁 2592 칸 (× CPL3 × novar × SMC) */
#define STUB2_GNW_SLOT  448u
#define STUB2_NW2_OFF   (STUB2_NW_OFF + 48u * STUB2_NW_SLOT)       /* SMC 판 (앞 48 칸은 MMIO 판) */
#define STUB2_GNW2_OFF  (STUB2_GNW_OFF + 1296u * STUB2_GNW_SLOT)
#define STUB2_GWC_OFF   1818624u                       /* §stk-commit 창 스텁 6 칸 (RD·WR × 폭) */
#define STUB2_GWC_SLOT  192u
#define STUB2_GNWC_OFF  (STUB2_GWC_OFF + 6u * STUB2_GWC_SLOT)     /* §stk-commit 비창 48 칸 (× CPL3 × novar × SMC) */
#define STUB2_GNWC_SLOT 640u
#define STUB2_TWC_OFF   (STUB2_GNWC_OFF + 48u * STUB2_GNWC_SLOT)  /* §stk-commit 느린 짝 6 칸 */
#define STUB2_PGNW_OFF  (STUB2_TWC_OFF + 6u * STUB2_TWIN)         /* §inl — 게이트 «뒤» 비창 스텁 48 칸 (RD·WR × 폭 × CPL3 × novar × SMC) */
#define STUB2_PGNW_SLOT 448u
#define STUB2_END_OFF   (STUB2_PGNW_OFF + 48u * STUB2_PGNW_SLOT)  /* 상주 영역의 끝 (proc 은 따로 — `jit_proc_area`) */
#define STUB2_MAP       1966080u
_Static_assert(STUB2_NW2_OFF + 48u * STUB2_NW_SLOT <= STUB2_GNW_OFF && STUB2_GNW2_OFF + 1296u * STUB2_GNW_SLOT <= STUB2_GWC_OFF
               && STUB2_END_OFF <= STUB2_MAP
               && STUB2_MAP <= (2u << 20) - (64u << 10), "§stub2 상주 영역 배치");
static unsigned stub_gidx(unsigned kind, unsigned wl, unsigned seg, unsigned shape, unsigned stk) { return (((kind * 3u + wl) * 6u + seg) * 3u + shape) * 2u + stk; }
static UINT8 *g_stub_nw[ST_NKIND][3][2][2][2], *g_stub_slow[ST_NKIND][3];
static UINT8 *g_stub_pgnw[2][3][2][2][2];             /* §inl — 자리가 게이트를 이미 돌렸다 (RSI = lin | 게이트 << 32): 게이트 비트 검사 + 비창 꼬리 */
static void stub_pop_m(jit_emit_t *e, int d)  { je_u8(e, 0x8F); je_u8(e, 0x85); je_u32(e, (UINT32)d); }     /* pop qword [rbp+d] */
static void stub_push_m(jit_emit_t *e, int d) { je_u8(e, 0xFF); je_u8(e, 0xB5); je_u32(e, (UINT32)d); }     /* push qword [rbp+d] */
static void stub_ld_r11(jit_emit_t *e, unsigned wl)                                                           /* r11d ← [rsi] (0 확장) */
{
    if (wl == 0u)      { je_u8(e, 0x44); je_u8(e, 0x0F); je_u8(e, 0xB6); je_u8(e, 0x1E); }
    else if (wl == 1u) { je_u8(e, 0x44); je_u8(e, 0x0F); je_u8(e, 0xB7); je_u8(e, 0x1E); }
    else               { je_u8(e, 0x44); je_u8(e, 0x8B); je_u8(e, 0x1E); }
}
static void stub_st_r11(jit_emit_t *e, unsigned wl)                                                           /* [rsi] ← r11 (폭) */
{
    if (wl == 0u)      { je_u8(e, 0x44); je_u8(e, 0x88); je_u8(e, 0x1E); }
    else if (wl == 1u) { je_u8(e, 0x66); je_u8(e, 0x44); je_u8(e, 0x89); je_u8(e, 0x1E); }
    else               { je_u8(e, 0x44); je_u8(e, 0x89); je_u8(e, 0x1E); }
}
static void stub_set_b(jit_emit_t *e, int d, UINT8 v) { je_u8(e, 0xC6); je_u8(e, 0x85); je_u32(e, (UINT32)d); je_u8(e, v); }   /* mov byte [rbp+d], v */
static void stub_ret_site(jit_emit_t *e)
{
    stub_push_m(e, JIT_STUB_DISP(stub_ret)); je_u8(e, 0xC3);
}
static void stub_jmp_rel32(jit_emit_t *e, const UINT8 *to)
{
    const INT64 rel = (INT64)(UINTN)to - (INT64)(UINTN)(e->buf + e->len + 5u);
    je_u8(e, 0xE9); je_u32(e, (UINT32)(INT32)rel);
}
static UINT8 stub_wtag_rd(unsigned kind) { return (UINT8)(kind == ST_RD); }
/* §stk-commit — SP 커밋 (스택 레시피의 비평탄 판 그대로 · 폭 = SS.D 를 `ss_ash` 로): esp = hi + ((esp ± w) 를 폭으로 접은 lo).
 *   RD(POP) = +w · WR(PUSH) = −w.  임시 RSI·RDI·RCX(대피) — 접근이 끝난 뒤라 RSI 는 죽었다 · 값은 R11.  플래그 무관. */
/* SS.D 폭 접기의 몸 — 들어올 때 ECX = ss_ash (0 · 16) · EDI = 새 SP 후보.  나갈 때 EDI = 폭으로 접은 lo · RSI = ESP 집의 hi
 *   (ECX 는 32 − ash 로 깨진다).  플래그 무관: B 판 = shlx/shrx · A 판(BMI2 없음) = `pushfq … popfq` 괄호 안 보통 시프트 (§stub-a). */
static void stub_emit_ssfold(jit_emit_t *e)
{
    if (g_mem_b) {
        je_shlx(e, 4u, JR_RDI, JR_RDI, JR_RCX); je_shrx(e, 4u, JR_RDI, JR_RDI, JR_RCX);
        je_not(e, 4u, JR_RCX); je_lea_w(e, 4u, JR_RCX, JR_RCX, 33);                                            /* ecx = 32 − ash */
        je_shrx(e, 8u, JR_RSI, JR_R12, JR_RCX); je_shlx(e, 8u, JR_RSI, JR_RSI, JR_RCX);                        /* hi */
        return;
    }
    je_u8(e, 0x9C);                                                                                            /* pushfq */
    je_u8(e, 0xD3); je_u8(e, 0xE7); je_u8(e, 0xD3); je_u8(e, 0xEF);                                            /* shl edi, cl ; shr edi, cl */
    je_not(e, 4u, JR_RCX); je_lea_w(e, 4u, JR_RCX, JR_RCX, 33);                                                /* ecx = 32 − ash */
    je_mov_rr64(e, JR_RSI, JR_R12);
    je_u8(e, 0x48); je_u8(e, 0xD3); je_u8(e, 0xEE); je_u8(e, 0x48); je_u8(e, 0xD3); je_u8(e, 0xE6);            /* shr rsi, cl ; shl rsi, cl — hi */
    je_u8(e, 0x9D);                                                                                            /* popfq */
}
static void stub_emit_spc(jit_emit_t *e, unsigned kind, unsigned wl)
{
    const int dsp = (kind == ST_WR) ? -(int)(1u << wl) : (int)(1u << wl);
    je_push_reg(e, JR_RCX);
    je_load_d(e, JR_RCX, 4u, JR_BASE, (int)offsetof(jit_cpu_t, ss_ash));
    je_rex_x(e, 4u, JR_RDI, JR_NONE, JR_R12); je_u8(e, 0x8D); je_mem(e, JR_RDI, JR_R12, JR_NONE, 0, dsp, 1);   /* lea edi,[r12+dsp] */
    stub_emit_ssfold(e);
    je_lea_bi(e, 4u, JR_R12, JR_RSI, JR_RDI, 0);                                                               /* esp = hi + lo — ESP 집 */
    je_pop_reg(e, JR_RCX);
}

/* RCX ← RSI 상위 << 32 (게이트 비트 — 0 ⇔ 통과) · 플래그·BMI2 무관 */
static void stub_gate_bits_rcx(jit_emit_t *e)
{
    ja_hi_part(e, JR_RCX, JR_RSI, JR_RCX);
}
JIT_ABI UINT8 *jit_stub2_slow_c(UINT64 ret, UINT64 kw, UINT64 lin);
JIT_ABI UINT32 jit_stub2_smc_c(UINT64 ret);
static UINT8 *g_stub_smc;

/* 비창 판정의 몸 — 들어올 때: [rsp] = 게스트 RCX (쌓았다) · RSI = lin (32) · RF 면 lin 은 stub_lin.
 *   쓰기 종류의 값: `pk` 면 RSI 상위 32 비트(평탄 자리 — R11 을 판정 임시로 비우되 메모리를 안 지난다) · 아니면 STRWVAL.
 *   `sm` = 코드 페이지 쓰기로 바꿔 낀 판 (SMC): 장치 갈래가 코드 페이지도 받고(쓰기 썽크의 §sg-fast) 쓰기 뒤 자기 수정을 본다.
 *   `sm` 이 아니면 (MMIO): 장치 태그라도 호스트 페이지가 있으면(코드 페이지) 느린 입구 — 자리 판정 §win-devx 와 같은 가름. */
static void stub_nw_miss(jit_emit_t *e, unsigned kind, unsigned wl, BOOLEAN pk)
{
    if (!g_mem_b) je_u8(e, 0x9D);                                      /* §stub-a — popfq (괄호를 푼다) */
    je_pop_reg(e, JR_RCX);
    if (pk) {                                                          /* 느린 입구 계약 = 값은 STRWVAL · RSI = lin */
        je_rorx(e, 8u, JR_R11, JR_RSI, 32u);
        je_store_d(e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);
        je_mov_rr_w(e, 4u, JR_RSI, JR_RSI);
    }
    stub_jmp_rel32(e, g_stub_slow[kind][wl]);
}
static void stub_emit_nw_tail(jit_emit_t *pe_, unsigned kind, unsigned wl, unsigned c3, unsigned dd, unsigned sm, BOOLEAN pk, BOOLEAN spc)
{
    jit_emit_t e = *pe_;
    const unsigned LN = (unsigned)__builtin_ctz(TLB_N);
    const UINT8 T = JR_R11, C = JR_RCX, w = (UINT8)(1u << wl);
    const BOOLEAN rdtag = stub_wtag_rd(kind), wrk = (kind == ST_WR || kind == ST_RB);
    UINT32 hit, dev, stale, sm_j, cp;
    /* ★§stub-a — BMI2 없는 호스트(A 판): 판정 전체를 `pushfq … popfq` 괄호 안에서 보통 시프트로 (출구마다 popfq — 적중 · 느린 입구 ·
     *   장치).  창 적중(창 스텁)은 B 판과 같다 — 괄호 값은 비창 자리(장치 · 코드 페이지)에서만 낸다.  A 판엔 `pk` 가 없다 (값은 STRWVAL). */
    const BOOLEAN A = !g_mem_b;
    if (A && pk) jit_strict_die("§stub-a", "A 판 비창 꼬리에 pk — 값은 STRWVAL 로 와야 한다");
    if (A) {
        je_u8(&e, 0x9C);                                               /* pushfq — [rsp] = 게스트 플래그 · [rsp+8] = 게스트 RCX */
        je_mov_rr_w(&e, 4u, JR_RDI, JR_RSI); je_shift_ri(&e, 5u, 4u, JR_RDI, 12u);   /* edi = lin >> 12 */
        je_mov_rr_w(&e, 4u, C, JR_RDI);      je_shift_ri(&e, 5u, 4u, C, 8u);          /* ecx = pg >> 8 */
        je_alu_rr(&e, JALU_ADD, 4u, JR_RDI, C);
        je_alu_ri(&e, JALU_AND, 4u, JR_RDI, TLB_N - 1u);
        je_shift_ri(&e, 4u, 4u, JR_RDI, TLB_ENT_SHIFT);               /* edi = TLB_IDX(pg) << 6 */
    } else {
    je_tlb_pre_lin_nf(&e, JR_RDI, JR_RSI, C);
    je_mov_imm(&e, C, 32u - LN);                 je_shlx(&e, 4u, JR_RDI, JR_RDI, C);
    je_mov_imm(&e, C, 32u - LN - TLB_ENT_SHIFT); je_shrx(&e, 4u, JR_RDI, JR_RDI, C);
    }
    je_load_abs64(&e, C, (UINT64)(UINTN)&g_tlb_base); je_lea_bi(&e, 8u, JR_RDI, JR_RDI, C, 0);   /* §tlb-ctx — 지금 벌 */
    je_lea_bi(&e, 4u, T, JR_RSI, JR_NONE, (int)w - 1);
    if (A) je_alu_ri(&e, JALU_AND, 4u, T, 0xFFFFF000u);
    else { je_mov_imm(&e, C, 12u); je_shrx(&e, 4u, T, T, C); je_shlx(&e, 4u, T, T, C); }
    je_load_d(&e, C, 4u, JR_RDI, (int)(rdtag ? (c3 ? offsetof(tlb_ent_t, tag_ru) : offsetof(tlb_ent_t, tag_rs))
                                              : (c3 ? offsetof(tlb_ent_t, tag_wu) : offsetof(tlb_ent_t, tag_ws))));
    je_not(&e, 4u, C);
    je_lea_bi(&e, 4u, C, T, C, 1);                                     /* ecx = P − 태그 (0 ⇔ RAM 적중) */
    je_u8(&e, 0xE3); hit = e.len; je_u8(&e, 0);                        /* jrcxz HIT */
    je_u8(&e, 0x8D); je_u8(&e, 0x49); je_u8(&e, 0x02);                 /* lea ecx,[rcx+2] — 장치 태그면 0 */
    je_u8(&e, 0xE3); dev = e.len; je_u8(&e, 0);                        /* jrcxz DEV */
    stub_nw_miss(&e, kind, wl, pk);                                    /* 그 밖 → 느린 입구 */
    e.buf[hit] = (UINT8)(e.len - (hit + 1u));                          /* HIT: RSI = hostpg + (lin & 0xFFF) */
    if (pk) je_rorx(&e, 8u, T, JR_RSI, 32u);                           /* 값 (아래 32 비트 연산이 RSI 상위를 지운다) */
    if (A) je_alu_ri(&e, JALU_AND, 4u, JR_RSI, 0xFFFu);
    else { je_mov_imm(&e, C, 20u); je_shlx(&e, 4u, JR_RSI, JR_RSI, C); je_shrx(&e, 4u, JR_RSI, JR_RSI, C); }
    je_load_d(&e, C, 8u, JR_RDI, (int)offsetof(tlb_ent_t, hostpg));
    je_lea_bi(&e, 8u, JR_RSI, JR_RSI, C, 0);
    if (A) je_u8(&e, 0x9D);                                            /* §stub-a — popfq */
    je_pop_reg(&e, C);
    if (kind == ST_RD) stub_ld_r11(&e, wl);
    else if (kind == ST_RF) { stub_ld_r11(&e, wl); je_load_d(&e, JR_RSI, 8, JR_BASE, JIT_STUB_DISP(stub_lin)); }
    else { if (!pk) je_load_d(&e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP); stub_st_r11(&e, wl); }
    if (spc) stub_emit_spc(&e, kind, wl);
    je_u8(&e, 0xC3);
    e.buf[dev] = (UINT8)(e.len - (dev + 1u));                          /* DEV: §pte-watch 세대 */
    je_load_d(&e, C, 4u, JR_RDI, (int)offsetof(tlb_ent_t, wgen));
    je_not(&e, 4u, C);
    je_movabs(&e, T, (UINT64)(UINTN)&g_pte_gen);
    je_load_d(&e, T, 4u, T, 0);
    je_lea_bi(&e, 4u, C, T, C, 1);                                     /* ecx = gen − 항목 세대 */
    je_u8(&e, 0xE3); stale = e.len; je_u8(&e, 0);                      /* jrcxz OK */
    stub_nw_miss(&e, kind, wl, pk);                                    /* 낡았다 → 느린 입구 (일반 길이 PTE 를 되읽는다) */
    e.buf[stale] = (UINT8)(e.len - (stale + 1u));
    if (!sm && kind != ST_RD) {                                        /* MMIO 판: 코드 페이지(호스트 포인터가 있다 · 쓰기만 DEV) → 느린 입구 */
        je_load_d(&e, C, 8u, JR_RDI, (int)offsetof(tlb_ent_t, hostpg));
        je_u8(&e, 0xE3); je_u8(&e, 2u);                                /* jrcxz +2 (진짜 장치) */
        je_u8(&e, 0xEB); cp = e.len; je_u8(&e, 0);                     /* jmp short → 느린 입구 */
    } else cp = 0u;
    /* ★§dev-direct 의 자격 (`jit_dev_direct_ok`) — 계측이 영역 입구에 사는 판(JIT_RECORD/REPLAY · dev-stat · mem-stat)은 장치를
     *   썽크로 직행하지 않는다: 썽크는 영역 콜백을 바로 불러 `region_read` 의 기록 훅을 안 지난다.  그 판의 장치 갈래는 느린 입구
     *   (잎 → `region_read`) 로.  안 그러면 같은 자리가 잎·썽크를 오가며 기록되는 읽기 수가 판마다 갈린다 (2026-10-24 tb35 DESYNC). */
    if (!jit_dev_direct_ok()) { stub_nw_miss(&e, kind, wl, pk); goto dev_done; }
    /* 장치 — 게스트 RCX 를 먼저 되돌린다 (썽크는 집 RAX·RCX·RDX 를 보존한다) → 호출처 RSP ≡ 0 (자리 ≡ 0 · call · pushfq) */
    if (A) je_u8(&e, 0x9D);                                            /* §stub-a — popfq (아래 pushfq 가 같은 값을 다시 쌓는다) */
    je_pop_reg(&e, C);
    je_u8(&e, 0x9C);                                                   /* pushfq — 게스트 플래그 (C 가 깬다) */
    if (!wrk) {                                                        /* 읽기 · RMW 앞 — 장치 값 (RMW 면 KEEP 도) */
        if (!jit_dev_thunk_get(wl, kind == ST_RF ? 1u : 0u, dd)) jit_strict_die("§stub2", "장치 읽기 썽크가 아직 없다");
        je_movabs(&e, T, (UINT64)(UINTN)jit_dev_thunk_get(wl, kind == ST_RF ? 1u : 0u, dd));
        je_call_reg(&e, T);
        if (wl == 0u)      { je_u8(&e, 0x44); je_u8(&e, 0x0F); je_u8(&e, 0xB6); je_u8(&e, 0xDE); }   /* movzx r11d, sil */
        else if (wl == 1u) { je_u8(&e, 0x44); je_u8(&e, 0x0F); je_u8(&e, 0xB7); je_u8(&e, 0xDE); }   /* movzx r11d, si */
        else               { je_u8(&e, 0x41); je_u8(&e, 0x89); je_u8(&e, 0xF3); }                    /* mov r11d, esi */
        je_u8(&e, 0x9D);
        if (kind == ST_RF) je_load_d(&e, JR_RSI, 8, JR_BASE, JIT_STUB_DISP(stub_lin));
        if (spc) stub_emit_spc(&e, kind, wl);
        je_u8(&e, 0xC3);
    } else {                                                           /* 쓰기 · RMW 뒤 — 쓰기 썽크 (SMC 판이면 코드 페이지는 §sg-fast) */
        if (pk) { je_rorx(&e, 8u, T, JR_RSI, 32u); je_mov_rr_w(&e, 4u, JR_RSI, JR_RSI); }
        je_store_d(&e, JR_RSI, 8, JR_BASE, JIT_PKEEP_DISP(0));         /* KEEP<4>[0] = lin */
        je_store_d(&e, JR_RDI, 8, JR_BASE, JIT_PKEEP_DISP(2));         /* KEEP<8>[2] = &항목 */
        if (pk) {
            if (wl == 0u)      { je_u8(&e, 0x41); je_u8(&e, 0x0F); je_u8(&e, 0xB6); je_u8(&e, 0xF3); }   /* movzx esi, r11b */
            else if (wl == 1u) { je_u8(&e, 0x41); je_u8(&e, 0x0F); je_u8(&e, 0xB7); je_u8(&e, 0xF3); }   /* movzx esi, r11w */
            else               { je_u8(&e, 0x44); je_u8(&e, 0x89); je_u8(&e, 0xDE); }                    /* mov esi, r11d */
        } else {
            je_load_d(&e, JR_RSI, 8, JR_BASE, JIT_STRWVAL_DISP);
            if (wl == 0u)      { je_u8(&e, 0x40); je_u8(&e, 0x0F); je_u8(&e, 0xB6); je_u8(&e, 0xF6); }   /* movzx esi, sil */
            else if (wl == 1u) { je_u8(&e, 0x0F); je_u8(&e, 0xB7); je_u8(&e, 0xF6); }                    /* movzx esi, si */
            else               { je_u8(&e, 0x89); je_u8(&e, 0xF6); }                                     /* mov esi, esi */
        }
        if (!jit_dev_thunk_put(wl, dd)) jit_strict_die("§stub2", "장치 쓰기 썽크가 아직 없다");
        je_movabs(&e, T, (UINT64)(UINTN)jit_dev_thunk_put(wl, dd));
        je_call_reg(&e, T);
        if (sm) {
            je_movabs(&e, T, (UINT64)(UINTN)&g_selfmod_hit);
            je_u8(&e, 0x41); je_u8(&e, 0x80); je_u8(&e, 0x3B); je_u8(&e, 0x00);   /* cmp byte [r11], 0 (플래그는 쌓여 있다) */
            sm_j = je_jcc_fwd(&e, 0x5);                                /* jne → 자기 수정 이탈 ([rsp] = rflags · [rsp+8] = 자리 반환 주소) */
            je_u8(&e, 0x9D);
            if (spc) stub_emit_spc(&e, kind, wl);                      /* 이탈 갈래는 명령을 다시 한다 — SP 는 그대로 */
            je_u8(&e, 0xC3);
            je_patch_fwd(&e, sm_j);
            if (!g_stub_smc) jit_strict_die("§stub2", "자기 수정 이탈이 아직 없다");
            stub_jmp_rel32(&e, g_stub_smc);
        } else {
            je_u8(&e, 0x9D);
            if (spc) stub_emit_spc(&e, kind, wl);
            je_u8(&e, 0xC3);
        }
    }
dev_done:
    if (cp) {                                                          /* MMIO 판의 코드 페이지 → 느린 입구 (C 가 그 자리를 SMC 판으로 바꿔 낀다) */
        e.buf[cp] = (UINT8)(e.len - (cp + 1u));
        stub_nw_miss(&e, kind, wl, pk);
    }
    *pe_ = e;
}

static void jit_build_stub2(void)
{
    UINT8 *page;
    const unsigned LN = (unsigned)__builtin_ctz(TLB_N);
    /* 링 0 VM 밖(JIT_RING0=0)에서도 선다 — 그때 블록은 전부 비창(`g_win_xl` 0)이라 비창 스텁·비창 proc 만 불린다.
     *   창 스텁은 구워 두지만 부르는 블록이 없다 (그 느린 길인 VM #PF 처리기도 밖에는 없다). */
    if (!jit_arena_reserve()) return;
    {   void *at = g_jit_arena_va + g_jit_arena_cap + (64u << 10);
        void *r = mmap(at, STUB2_MAP, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (r != at) { serial_printf("[jit] §stub2: 상주 영역을 못 붙였다 — 끈다\n"); return; }
        page = (UINT8 *)r;
        serial_printf("[jit] 코드 지도: stub2 %p (+%x) · 아레나 %p cap %x\n", r, (UINT64)STUB2_MAP, g_jit_arena_va, (UINT64)g_jit_arena_cap); }
    g_je_no_bmi2 = (UINT8)!g_mem_b; g_je_bmi2_bad = 0u;              /* §stub-a — A 판 호스트의 스텁은 BMI2 를 한 바이트도 안 낸다 */
    /* 느린 짝 (먼저 — 느린 입구가 그리로 뛴다) · §stk-commit 판 (RD·WR) 은 자리로 돌아가기 전에 SP 커밋 */
    for (unsigned kind = 0; kind < ST_NKIND; kind++)
        for (unsigned wl = 0; wl < 3u; wl++)
        for (unsigned spc = 0; spc < 2u; spc++) {
            jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
            UINT32 toG, toJ;
            if (spc && kind > ST_WR) continue;                              /* SP 커밋 짝은 게이트 스텁만 부른다 */
            if (spc) { e.buf = page + STUB2_TWC_OFF + (kind * 3u + wl) * STUB2_TWIN; e.cap = STUB2_TWIN; }
            else     { e.buf = page + STUB2_TWIN_OFF + (kind * 3u + wl) * STUB2_TWIN; e.cap = STUB2_TWIN; }
            stub_pop_m(&e, JIT_STUB_DISP(stub_ret));                               /* 반환 주소 → 칸 (스택 깊이 = 착지와 같다) */
            if (kind == ST_RD) {
                je_mov_rr_w(&e, 4u, JR_RSI, JR_RSI);                               /* mov esi,esi — 게이트 비트를 벗긴다 (기존 스텁은 lin 만 받는다) */
                je_u8(&e, 0x9C);                                                   /* pushfq */
                je_call_mem_d(&e, JR_BASE, JIT_STUB_DISP(stub_tgt));               /* RDSTUB — RSI = &scratch(값) 또는 호스트 포인터 */
                je_u8(&e, 0x9D);                                                   /* popfq */
                stub_ld_r11(&e, wl);
                if (spc) stub_emit_spc(&e, kind, wl);
                stub_ret_site(&e);
            } else if (kind == ST_WR) {
                je_mov_rr_w(&e, 4u, JR_RSI, JR_RSI);
                je_u8(&e, 0x9C);
                je_call_mem_d(&e, JR_BASE, JIT_STUB_DISP(stub_tgt));               /* WF_GEN — R: 스크래치 · R+2: join(RAM) */
                je_u8(&e, 0xEB); toG = e.len; je_u8(&e, 0);                        /* R: jmp short G */
                je_u8(&e, 0x9D);                                                   /* R+2: popfq */
                je_load_d(&e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);
                stub_st_r11(&e, wl);
                if (spc) stub_emit_spc(&e, kind, wl);
                stub_ret_site(&e);
                je_patch_fwd8(&e, toG);                                            /* G: */
                je_u8(&e, 0x9D);
                je_load_d(&e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);
                stub_st_r11(&e, wl);                                               /* 스크래치 */
                je_u8(&e, 0x9C);
                je_load_d(&e, JR_R11, 4, JR_BASE, JIT_STUB_DISP(stub_pk2));
                je_call_mem_d(&e, JR_BASE, JIT_STUB_DISP(stub_tgt2));              /* WB — 커밋 · 자기 수정 */
                je_u8(&e, 0x9D);
                if (spc) stub_emit_spc(&e, kind, wl);
                stub_ret_site(&e);
            } else if (kind == ST_RF) {
                je_store_d(&e, JR_RSI, 8, JR_BASE, JIT_STUB_DISP(stub_lin));       /* 뒤 스텁이 다시 쓸 lin | 게이트 */
                je_mov_rr_w(&e, 4u, JR_RSI, JR_RSI);
                je_u8(&e, 0x9C);
                je_call_mem_d(&e, JR_BASE, JIT_STUB_DISP(stub_tgt));               /* WF_GEN (RMW) — 옛 값을 읽는다 */
                je_u8(&e, 0xEB); toG = e.len; je_u8(&e, 0);                        /* R: jmp short G */
                je_u8(&e, 0x9D);                                                   /* R+2 (join · RSI = 호스트 포인터) */
                stub_set_b(&e, JIT_STUB_DISP(stub_rmwj), 1u);
                je_store_d(&e, JR_RSI, 8, JR_BASE, JIT_STUB_DISP(stub_rmwp));
                stub_ld_r11(&e, wl);
                je_load_d(&e, JR_RSI, 8, JR_BASE, JIT_STUB_DISP(stub_lin));
                stub_set_b(&e, JIT_STUB_DISP(stub_rmwv), 1u);
                stub_ret_site(&e);
                je_patch_fwd8(&e, toG);                                            /* G (스크래치에 옛 값) */
                je_u8(&e, 0x9D);
                stub_set_b(&e, JIT_STUB_DISP(stub_rmwj), 0u);
                je_store_d(&e, JR_RSI, 8, JR_BASE, JIT_STUB_DISP(stub_rmwp));
                stub_ld_r11(&e, wl);
                je_load_d(&e, JR_RSI, 8, JR_BASE, JIT_STUB_DISP(stub_lin));
                stub_set_b(&e, JIT_STUB_DISP(stub_rmwv), 1u);
                stub_ret_site(&e);
            } else {                                                               /* ST_RB — 앞 짝이 남긴 자리로 (값 = STRWVAL) */
                je_u8(&e, 0x9C);                                                   /* pushfq (cmp 가 깬다 — WB 괄호도 이것) */
                stub_set_b(&e, JIT_STUB_DISP(stub_rmwv), 0u);
                je_load_d(&e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);
                je_load_d(&e, JR_RSI, 8, JR_BASE, JIT_STUB_DISP(stub_rmwp));
                je_u8(&e, 0x80); je_u8(&e, 0xBD); je_u32(&e, (UINT32)JIT_STUB_DISP(stub_rmwj)); je_u8(&e, 0);   /* cmp byte [rbp+rmwj], 0 */
                je_u8(&e, 0x75); toJ = e.len; je_u8(&e, 0);                        /* jne J (join) */
                stub_st_r11(&e, wl);                                               /* 스크래치 */
                je_load_d(&e, JR_R11, 4, JR_BASE, JIT_STUB_DISP(stub_pk2));
                je_call_mem_d(&e, JR_BASE, JIT_STUB_DISP(stub_tgt2));              /* WB */
                je_u8(&e, 0x9D);
                stub_ret_site(&e);
                je_patch_fwd8(&e, toJ);                                            /* J: 호스트 포인터에 바로 */
                stub_st_r11(&e, wl);
                je_u8(&e, 0x9D);
                stub_ret_site(&e);
            }
            if (e.overflow) jit_strict_die("§stub2", "느린 짝이 칸을 넘었다");
            if (spc)      g_stub_twinc[kind][wl] = e.buf;
            else          g_stub_twin[kind][wl] = e.buf;
        }
    /* 느린 입구 — [rsp] = 자리 반환 주소 · RSI = lin · (쓰기·RMW 뒤: 값은 STRWVAL 에).  C 가 자리 표를 찾아 짐·짝 주소를 칸에 적는다 */
    for (unsigned kind = 0; kind < ST_NKIND; kind++)
        for (unsigned wl = 0; wl < 3u; wl++) {
            jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
            static const UINT8 regs[9] = { JR_RAX, JR_RCX, JR_RDX, JR_RSI, JR_RDI, JR_R8, JR_R9, JR_R10, JR_R11 };
            e.buf = page + STUB2_SLOW_OFF + (kind * 3u + wl) * STUB2_SLOW_SLOT; e.cap = STUB2_SLOW_SLOT;
            je_u8(&e, 0x9C);                                                       /* pushfq */
            for (int q = 0; q < 9; q++) je_push_reg(&e, regs[q]);
            je_u8(&e, 0x48); je_u8(&e, 0x8B); je_u8(&e, 0x7C); je_u8(&e, 0x24); je_u8(&e, 80);   /* mov rdi, [rsp+80] = 자리 반환 주소 */
            je_mov_imm(&e, JR_RSI, kind << 2 | wl);                                /* esi = 종류·폭 */
            je_u8(&e, 0x48); je_u8(&e, 0x8B); je_u8(&e, 0x54); je_u8(&e, 0x24); je_u8(&e, 40);   /* mov rdx, [rsp+40] = lin (쌓은 RSI) */
            je_mov_rr64(&e, JR_R11, JR_RSP);
            je_u8(&e, 0x48); je_u8(&e, 0x83); je_u8(&e, 0xE4); je_u8(&e, 0xF0);    /* and rsp, -16 (플래그는 쌓았다) */
            je_push_reg(&e, JR_R11); je_push_reg(&e, JR_R11);
            je_movabs(&e, JR_RAX, JIT_C_ADDR(jit_stub2_slow_c));
            je_call_reg(&e, JR_RAX);
            je_store_d(&e, JR_RAX, 8, JR_BASE, JIT_STUB_DISP(stub_jmp));
            je_u8(&e, 0x5C);                                                       /* pop rsp — 정렬 앞 RSP */
            for (int q = 8; q >= 0; q--) je_pop_reg(&e, regs[q]);
            je_u8(&e, 0x9D);                                                       /* popfq */
            je_load_d(&e, JR_R11, 4, JR_BASE, JIT_STUB_DISP(stub_pk1));            /* 짐 */
            je_u8(&e, 0xFF); je_u8(&e, 0xA5); je_u32(&e, (UINT32)JIT_STUB_DISP(stub_jmp));   /* jmp [rbp+stub_jmp] → 느린 짝 */
            if (e.overflow) jit_strict_die("§stub2", "느린 입구가 칸을 넘었다");
            g_stub_slow[kind][wl] = e.buf;
        }
    /* 창 스텁 */
    for (unsigned kind = 0; kind < ST_NKIND; kind++)
        for (unsigned wl = 0; wl < 3u; wl++) {
            jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
            e.buf = page + (kind * 3u + wl) * STUB2_SLOT; e.cap = STUB2_SLOT;
            if (kind == ST_RD || kind == ST_RF) { je_u8(&e, JIT_WSEG); stub_ld_r11(&e, wl); }
            if (kind != ST_RD)                  { je_u8(&e, JIT_WSEG); stub_st_r11(&e, wl); }   /* gs 는 66 앞이어도 된다 */
            je_u8(&e, 0xC3);
            if (e.overflow) jit_strict_die("§stub2", "창 스텁이 칸을 넘었다");
            g_stub_win[kind][wl] = e.buf;
        }
    /* 자기 수정 이탈 (비창 쓰기 스텁의 장치 갈래가 `g_selfmod_hit` 를 보면) — [rsp] = 게스트 rflags · [rsp+8] = 자리 반환 주소.
     *   쓰기는 이미 끝났다.  C 가 자리 표에서 k · 플래그 잔류 · defer 를 찾는다 → WB 직행 스텁의 소프트 폴트와 같은 되감기. */
    {   jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
        static const UINT8 regs[9] = { JR_RAX, JR_RCX, JR_RDX, JR_RSI, JR_RDI, JR_R8, JR_R9, JR_R10, JR_R11 };
        UINT32 nd, nl;
        e.buf = page + STUB2_SLOW_OFF + ST_NKIND * 3u * STUB2_SLOW_SLOT; e.cap = 256u;
        for (int q = 0; q < 9; q++) je_push_reg(&e, regs[q]);
        je_u8(&e, 0x48); je_u8(&e, 0x8B); je_u8(&e, 0x7C); je_u8(&e, 0x24); je_u8(&e, 80);   /* mov rdi, [rsp+80] = 자리 반환 주소 */
        je_mov_rr64(&e, JR_R11, JR_RSP);
        je_u8(&e, 0x48); je_u8(&e, 0x83); je_u8(&e, 0xE4); je_u8(&e, 0xF0);    /* and rsp, -16 (게스트 플래그는 [r11+72] 에 있다) */
        je_push_reg(&e, JR_R11); je_push_reg(&e, JR_R11);
        je_movabs(&e, JR_RAX, JIT_C_ADDR(jit_stub2_smc_c));
        je_call_reg(&e, JR_RAX);
        je_store_d(&e, JR_RAX, 4, JR_BASE, JIT_STUB_DISP(stub_pk1));            /* k | 잔류<<16 | defer<<17 */
        je_u8(&e, 0x5C);                                                       /* pop rsp */
        for (int q = 8; q >= 0; q--) je_pop_reg(&e, regs[q]);
        je_load_d(&e, JR_RSI, 4, JR_BASE, JIT_STUB_DISP(stub_pk1));
        je_u8(&e, 0xF7); je_u8(&e, 0xC6); je_u32(&e, 1u << 17);                /* test esi, defer (플래그는 쌓여 있다) */
        nd = je_jcc_fwd(&e, 0x4);
        je_u8(&e, 0x9D); je_u8(&e, 0xC3);                                      /* 지연판: popfq ; ret → 자리로 (뒤가 표식을 본다) */
        je_patch_fwd(&e, nd);
        je_u8(&e, 0xF7); je_u8(&e, 0xC6); je_u32(&e, 1u << 16);                /* test esi, 잔류 */
        je_alu_ri(&e, JALU_AND, 4, JR_RSI, 0xFFFFu);                           /* (and 가 ZF 를 덮지 않게 먼저 분기 자리를 정한다) */
        nl = 0; (void)nl;
        {   /* 잔류 비트를 다시 본다 — and 가 ZF 를 깼으므로 칸에서 */
            je_u8(&e, 0xF6); je_u8(&e, 0x85); je_u32(&e, (UINT32)(JIT_STUB_DISP(stub_pk1) + 2)); je_u8(&e, 1u);   /* test byte [rbp+pk1+2], 1 */
            UINT32 dead = je_jcc_fwd(&e, 0x4);                                 /* jz → 죽은 자리 */
            je_u8(&e, 0x9D);                                                   /* popfq — 게스트 플래그 */
            je_u8(&e, 0x48); je_u8(&e, 0x8D); je_u8(&e, 0x64); je_u8(&e, 0x24); je_u8(&e, 0x08);   /* lea rsp,[rsp+8] — 자리 반환 주소 */
            je_u8(&e, 0x56); je_flags_merge(&e, JIT_RFLAGS_DISP); je_u8(&e, 0x5E);
            UINT32 ex = je_jmp_fwd(&e);
            je_patch_fwd(&e, dead);
            je_u8(&e, 0x48); je_u8(&e, 0x8D); je_u8(&e, 0x64); je_u8(&e, 0x24); je_u8(&e, 0x10);   /* lea rsp,[rsp+16] — 플래그 · 반환 주소 */
            je_patch_fwd(&e, ex); }
        je_exit_cyc_dyn(&e);
        je_exit_to_c(&e, TRUE);
        if (e.overflow) jit_strict_die("§stub2", "자기 수정 이탈이 칸을 넘었다");
        g_stub_smc = e.buf;
    }
    /* 비창 스텁 — 지금 자리 전용 판정(§win-site · §win-devx)과 같은 판정: TLB 항목 · P = (lin+w−1) 페이지 · ecx = P − 태그 →
     *   0 = RAM 적중(호스트 포인터) · +2 하면 0 = 장치 태그(P | DEV) → §pte-watch 세대 → 장치 직행 썽크 (코드 페이지 쓰기도 쓰기
     *   썽크의 §sg-fast 로 간다) · 그 밖 = 느린 입구.  플래그 무관 (rorx · shlx/shrx · lea · not · jrcxz), 분기는 판정마다 하나. */
    for (unsigned kind = 0; kind < ST_NKIND; kind++)
        for (unsigned wl = 0; wl < 3u; wl++)
            for (unsigned c3 = 0; c3 < 2u; c3++)
            for (unsigned dd = 0; dd < 2u; dd++)
            for (unsigned sm = 0; sm < 2u; sm++) {
                jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
                const BOOLEAN wrk = (kind == ST_WR || kind == ST_RB);
                e.buf = page + (sm ? STUB2_NW2_OFF : STUB2_NW_OFF) + (((kind * 3u + wl) * 2u + c3) * 2u + dd) * STUB2_NW_SLOT; e.cap = STUB2_NW_SLOT;
                if (wrk && !g_mem_b) je_store_d(&e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);   /* §stub-a — 값은 칸으로 (rorx 없이) */
                else if (wrk) {                                                 /* 값 → RSI 상위 (판정이 R11 을 쓴다 · RSI 상위는 0 — 평탄 자리) */
                    je_mov_rr_w(&e, 4u, JR_R11, JR_R11);
                    je_rorx(&e, 8u, JR_R11, JR_R11, 32u);
                    je_lea_bi(&e, 8u, JR_RSI, JR_RSI, JR_R11, 0);
                }
                if (kind == ST_RF) je_store_d(&e, JR_RSI, 8, JR_BASE, JIT_STUB_DISP(stub_lin));
                je_push_reg(&e, JR_RCX);
                stub_emit_nw_tail(&e, kind, wl, c3, dd, sm, (BOOLEAN)(wrk && g_mem_b), FALSE);
                if (e.overflow) jit_strict_die("§stub2", "비창 스텁이 칸을 넘었다");
                g_stub_nw[kind][wl][c3][dd][sm] = e.buf;
            }
    /* 게이트 스텁 (단계 2 — 비평탄) — 자리는 게이트 «앞» 오프셋을 RSI 로 넘긴다.  게이트는 EA 머리의 B 판 그대로(§z0-merge 의 분기 없는
     *   합치기: RSI = lin | 게이트 << 32 — 실패면 창 밖을 짚어 폴트 → 처리기가 세그 실패로 안다).  RB 는 게이트 없는 스텁 (앞이 남긴 RSI). */
    for (unsigned kind = 0; kind < 3u; kind++)
        for (unsigned wl = 0; wl < 3u; wl++)
            for (unsigned seg = 0; seg < 6u; seg++)
                for (unsigned shape = 0; shape < 3u; shape++)
                for (unsigned stk = 0; stk < 2u; stk++)
                for (unsigned spc = 0; spc < 2u; spc++) {                         /* §stk-commit — SS · 일반 모양 · SP 접기 · RD/WR 만 */
                    const BOOLEAN wrk = (kind != ST_RD);
                    if (spc && !(kind != ST_RF && seg == VM_SEG_SS && shape == 0u && stk)) continue;
                    for (unsigned nw = 0; nw < 9u; nw++) {                         /* 0 = 창 · 1..8 = 비창 (CPL3 × novar × SMC) */
                        jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
                        const unsigned c3 = ((nw - 1u) >> 1) & 1u, dd = (nw - 1u) & 1u, sm = (nw - 1u) >> 2, gi = stub_gidx(kind, wl, seg, shape, stk);
                        if (spc) {
                            if (nw == 0u) { e.buf = page + STUB2_GWC_OFF + (kind * 3u + wl) * STUB2_GWC_SLOT; e.cap = STUB2_GWC_SLOT; }
                            else          { e.buf = page + STUB2_GNWC_OFF + ((((kind * 3u + wl) * 2u + c3) * 2u + dd) * 2u + sm) * STUB2_GNWC_SLOT; e.cap = STUB2_GNWC_SLOT; }
                        } else if (nw == 0u) { e.buf = page + STUB2_GW_OFF + gi * STUB2_GW_SLOT; e.cap = STUB2_GW_SLOT; }
                        else          { e.buf = page + (sm ? STUB2_GNW2_OFF : STUB2_GNW_OFF) + (gi * 4u + ((nw - 1u) & 3u)) * STUB2_GNW_SLOT; e.cap = STUB2_GNW_SLOT; }
                        if (kind == ST_WR) je_store_d(&e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);   /* 일반 게이트·판정이 R11 을 쓴다 */
                        je_push_reg(&e, JR_RCX);
                        if (stk) jit_emit_ss_fold_rsi(&e);                             /* SP 폭 = SS.D (EA 머리의 스택 갈래 그대로) */
                        jit_emit_seg_gate_merge(&e, (UINT8)seg, (UINT8)(1u << wl), wrk, shape);   /* RSI = lin | 게이트 상위 */
                        if (nw == 0u) {
                            je_pop_reg(&e, JR_RCX);
                            if (kind == ST_WR) je_load_d(&e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);
                            if (kind == ST_RD || kind == ST_RF) { je_u8(&e, JIT_WSEG); stub_ld_r11(&e, wl); }
                            if (kind != ST_RD)                  { je_u8(&e, JIT_WSEG); stub_st_r11(&e, wl); }
                            if (spc) stub_emit_spc(&e, kind, wl);
                            je_u8(&e, 0xC3);
                            if (e.overflow) jit_strict_die("§stub2", "게이트 창 스텁이 칸을 넘었다");
                            if (spc) g_stub_gwc[kind][wl] = e.buf;
                            else     g_stub_gw[kind][wl][seg][shape][stk] = e.buf;
                        } else {
                            UINT32 ok;
                            stub_gate_bits_rcx(&e);
                            je_u8(&e, 0xE3); ok = e.len; je_u8(&e, 0);                 /* jrcxz OK */
                            je_pop_reg(&e, JR_RCX);
                            stub_jmp_rel32(&e, g_stub_slow[kind][wl]);                 /* 세그 실패 → 느린 입구 (짝이 게이트 비트를 벗기고 proc 이 폴트) */
                            e.buf[ok] = (UINT8)(e.len - (ok + 1u));
                            if (kind == ST_RF) je_store_d(&e, JR_RSI, 8, JR_BASE, JIT_STUB_DISP(stub_lin));
                            stub_emit_nw_tail(&e, kind, wl, c3, dd, sm, FALSE, spc);
                            if (e.overflow) jit_strict_die("§stub2", "게이트 비창 스텁이 칸을 넘었다");
                            if (spc) g_stub_gnwc[kind][wl][c3][dd][sm] = e.buf;
                            else     g_stub_gnw[kind][wl][seg][shape][stk][c3][dd][sm] = e.buf;
                        }
                    }
                }
    /* §inl — 게이트 «뒤» 비창 스텁 (인라인 자리를 바꿔 끼우면 부른다): 자리가 게이트를 이미 돌렸다 (RSI = lin | 게이트 << 32) —
     *   게이트 비창 스텁에서 게이트 계산만 뺀 몸이다 (게이트 비트 검사 → 실패면 느린 입구 · 아니면 비창 꼬리). */
    for (unsigned kind = 0; kind < 2u; kind++)
        for (unsigned wl = 0; wl < 3u; wl++)
            for (unsigned nw = 1; nw < 9u; nw++) {                             /* 1..8 = 비창 (CPL3 × novar × SMC) — 게이트 비창 스텁과 같은 번호 */
                jit_emit_t e; __builtin_memset(&e, 0, sizeof e);
                const unsigned c3 = ((nw - 1u) >> 1) & 1u, dd = (nw - 1u) & 1u, sm = (nw - 1u) >> 2;
                UINT32 ok;
                e.buf = page + STUB2_PGNW_OFF + ((((kind * 3u + wl) * 2u + c3) * 2u + dd) * 2u + sm) * STUB2_PGNW_SLOT; e.cap = STUB2_PGNW_SLOT;
                if (kind == ST_WR) je_store_d(&e, JR_R11, 8, JR_BASE, JIT_STRWVAL_DISP);   /* 비창 꼬리의 쓰기 값은 칸에서 */
                je_push_reg(&e, JR_RCX);
                stub_gate_bits_rcx(&e);
                je_u8(&e, 0xE3); ok = e.len; je_u8(&e, 0);                         /* jrcxz OK */
                je_pop_reg(&e, JR_RCX);
                stub_jmp_rel32(&e, g_stub_slow[kind][wl]);                         /* 세그 실패 → 느린 입구 */
                e.buf[ok] = (UINT8)(e.len - (ok + 1u));
                stub_emit_nw_tail(&e, kind, wl, c3, dd, sm, FALSE, FALSE);
                if (e.overflow) jit_strict_die("§stub2", "게이트 뒤 비창 스텁이 칸을 넘었다");
                g_stub_pgnw[kind][wl][c3][dd][sm] = e.buf;
            }
    g_je_no_bmi2 = 0u;
    if (g_je_bmi2_bad) jit_strict_die("§stub-a", "A 판 호스트의 스텁이 BMI2 를 냈다 (이 호스트 밖에서는 #UD)");
    g_stub_base = page;
    serial_printf("[jit] §stub2: 켬 (%a 판) · 스텁 %lx\n", (UINT64)(UINTN)(g_mem_b ? "B" : "A"), (UINT64)(UINTN)page);
}

/* 자리 표 조회 — 반환 주소 → 줄 (오프셋 오름차순: 방출 순서) */
static const jit_stssite_t *stub2_find(const jit_block_t *b, UINT64 ret, unsigned *qi)
{
    unsigned n, lo = 0, hi;
    const jit_stssite_t *t;
    if (!b || ret < (UINT64)(UINTN)b->fn || ret >= (UINT64)(UINTN)b->fn + b->code_len) return (const jit_stssite_t *)0;
    t = jit_block_sts(b, &n);
    hi = n;
    {   const UINT16 off = (UINT16)(ret - (UINT64)(UINTN)b->fn);
        while (lo < hi) { unsigned m = (lo + hi) / 2u; if (t[m].off < off) lo = m + 1u; else hi = m; }
        if (lo < n && t[lo].off == off) { *qi = lo; return t; } }
    return (const jit_stssite_t *)0;
}
static const jit_stssite_t *stub2_lookup(UINT64 ret, unsigned *qi)
{
    return stub2_find(jit_cur_block(), ret, qi);
}
static unsigned stub2_k(const jit_stssite_t *t) { return t->k; }
static UINT8 *stub2_twin(const jit_stssite_t *t, unsigned fk, unsigned wl)
{
    return FL_SPC(t->fl) ? g_stub_twinc[fk][wl] : g_stub_twin[fk][wl];
}
/* 짐·칸 세우기 — 폴트 처리기와 느린 입구가 같이 쓴다.  돌려주는 값 = 실제로 갈 종류 (RB 인데 앞이 빠른 길이었으면 WR). */
static int stub2_setup(const jit_stssite_t *t, unsigned kind, unsigned wl, int segfail, UINT32 *pk)
{
    jit_vcpu_t *v = jit_vcpu_of(g_jit_active_c);
    const unsigned wi = wl, pe = FL_PE(t->fl), k = stub2_k(t), seg = FL_SEG(t->fl);
    if (kind == ST_RB && !v->stub_rmwv) kind = ST_WR;                       /* 앞이 빠른 길이었다 — 순수 쓰기처럼 (값 = STRWVAL) */
    switch (kind) {
    case ST_RD:
        *pk = k | ((wi * 12u + seg * 2u + pe) << 16);
        v->stub_tgt = ((t->fl & 1u) && segfail == 0) ? v->rd_stub[4u + (wi * 2u + FL_C3(t->fl)) * 4u + t->ix] : v->rd_stub[t->ix];
        break;
    case ST_WR:
        *pk = k | ((wi * 24u + seg * 4u + pe) << 16);
        v->stub_tgt  = v->wf_stub[WF_GEN(t->ix)];
        v->stub_tgt2 = v->wb_stub[WB_IX(wi, t->ixb, 0u)];
        v->stub_pk2  = k | ((wi * 24u + seg * 4u + ((t->fl & 2u) ? 2u : 0u) + pe) << 16);
        break;
    case ST_RF:
        *pk = k | ((wi * 24u + seg * 4u + 2u + pe) << 16);
        v->stub_tgt = v->wf_stub[WF_GEN(t->ix)];
        break;
    default:                                                                 /* ST_RB */
        *pk = 0u;
        v->stub_tgt2 = v->wb_stub[WB_IX(wi, t->ixb, 0u)];
        v->stub_pk2  = k | ((wi * 24u + seg * 4u + ((t->fl & 2u) ? 2u : 0u) + pe) << 16);
        break;
    }
    return (int)kind;
}
/* ══ 바꿔 끼우기 · 되돌리기 ══
 *   우리 사정의 폴트(WF_OURS)면 자리의 `call` 대상을 비창 스텁으로: 코드 페이지 쓰기(SMC)면 SMC 판, 그 밖(장치 등)이면 MMIO 판.
 *   MMIO 판이 코드 페이지를 만나면 느린 입구 → C 가 SMC 판으로 다시 바꿔 낀다.
 *   되돌리기 (§wsite-decay 의 스텁 판): 바꿔 낀 자리를 목록에 적고, `WSD_EPOCHS` 세대(2 s)마다 사슬 입구에서 전부 창 스텁으로
 *   되돌린다 — 아직 장치·코드 페이지를 밟는 자리는 다음 접근의 폴트 한 번으로 다시 바뀐다 (빠른 길에 표식 저장이 없다). */
#define STUB2_PL_N 65536u
typedef struct { jit_block_t *b; UINT16 off; const UINT8 *win; } stub2_pl_t;   /* win ≠ 0 = §stkproc 블록의 proc 호출 자리 */
static stub2_pl_t g_stub_pl[STUB2_PL_N];
static UINT32 g_stub_pl_n, g_stub_pl_ep;
/* 자리의 비창 스텁 (sm = SMC 판) */
static const UINT8 *stub2_nw_target(const jit_stssite_t *s, unsigned sm)
{
    const unsigned sk_ = KW_KIND(s->kw), dd_ = ((sk_ == ST_WR || sk_ == ST_RB) ? (s->ixb >> 1) : (s->ix >> 1)) & 1u;   /* novar — 썽크가 var 를 안 대피해도 되나 */
    return FL_SPC(s->fl) ? g_stub_gnwc[sk_][KW_WL(s->kw)][FL_C3(s->fl)][dd_][sm]
         : (s->il && KW_G(s->kw) && !(s->nw & 2u)) ? g_stub_pgnw[sk_][KW_WL(s->kw)][FL_C3(s->fl)][dd_][sm]   /* §inl — 자리가 게이트를 돌렸다 (§zdw 자리는 안 돌렸다) */
         : KW_G(s->kw) ? g_stub_gnw[sk_][KW_WL(s->kw)][FL_SEG(s->fl)][KW_SHAPE(s->kw)][KW_STK(s->kw)][FL_C3(s->fl)][dd_][sm]
                       : g_stub_nw[sk_][KW_WL(s->kw)][FL_C3(s->fl)][dd_][sm];
}
static const UINT8 *stub2_win_target(const jit_stssite_t *s)
{
    if (s->nw & 1u) return stub2_nw_target(s, 0u);            /* 창 없는 블록의 자리 — «집» 은 비창 스텁 */
    if (s->nw & 2u) return g_stub_win[KW_KIND(s->kw)][KW_WL(s->kw)];   /* §zdw — ZD 창이 하한을 대신한다: 게이트 없는 창 스텁 */
    return FL_SPC(s->fl) ? g_stub_gwc[KW_KIND(s->kw)][KW_WL(s->kw)]
         : KW_G(s->kw) ? g_stub_gw[KW_KIND(s->kw)][KW_WL(s->kw)][FL_SEG(s->fl)][KW_SHAPE(s->kw)][KW_STK(s->kw)]
                       : g_stub_win[KW_KIND(s->kw)][KW_WL(s->kw)];
}
static BOOLEAN stub2_set_target(jit_block_t *b, const jit_stssite_t *s, const UINT8 *to)
{
    UINT8 *at = (UINT8 *)(void *)b->fn + s->off - 4u;
    const INT64 rel = (INT64)(UINTN)to - (INT64)(UINTN)(at + 4);
    if (rel != (INT64)(INT32)rel) return FALSE;
    if (s->il && at[-1] != 0xE8u) {                                           /* §inl — 인라인 접근 → [nop] call rel32 (반환 주소 = 접근 끝 = off) */
        UINT8 *const st = (UINT8 *)(void *)b->fn + s->off - s->il;
        for (unsigned i = 0; i + 5u < s->il; i++) st[i] = 0x90u;
        at[-1] = 0xE8u;
        g_stub_ipatch++;
    }
    if (at[-1] != 0xE8u) return FALSE;
    __builtin_memcpy(at, &(INT32){ (INT32)rel }, 4);
    return TRUE;
}
/* 자리 q (RMW 면 짝까지) 를 비창 스텁 (sm = SMC 판) 으로 */
static void stub2_patch_site(jit_block_t *b, const jit_stssite_t *t, unsigned q, unsigned sm)
{
    const unsigned kind = KW_KIND(t[q].kw);
    const unsigned qs[2] = { q, kind == ST_RF ? q + 1u : kind == ST_RB ? q - 1u : q };
    unsigned n_; (void)jit_block_sts(b, &n_);
    for (unsigned z = 0; z < (qs[1] != q ? 2u : 1u); z++) {
        const jit_stssite_t *s = &t[qs[z]];
        if (qs[z] >= n_ || s->k != t[q].k) continue;
        {   const UINT8 *to = stub2_nw_target(s, sm);
            if (!stub2_set_target(b, s, to)) continue;
            g_stub_patched++;
            if (g_stub_pl_n < STUB2_PL_N) { g_stub_pl[g_stub_pl_n].b = b; g_stub_pl[g_stub_pl_n].off = s->off; g_stub_pl[g_stub_pl_n].win = (const UINT8 *)0; g_stub_pl_n++; }
            else g_stub_pl_full++; }
    }
}
/* 되돌리기 — 사슬 입구 (블록 프레임 밖) 에서만.  블록이 죽었거나 다시 쓰였으면 그 블록의 자리 표로 다시 찾는다. */
static void stub2_decay(unsigned epochs)
{
    if (!g_stub_base || g_cpw_epoch - g_stub_pl_ep < epochs) return;
    g_stub_pl_ep = g_cpw_epoch;
    for (UINT32 i = 0; i < g_stub_pl_n; i++) {
        jit_block_t *b = g_stub_pl[i].b;
        unsigned q;
        const jit_stssite_t *t;
        if (!b->code_len) continue;
        if (g_stub_pl[i].win) {                                                    /* §stkproc — 블록의 proc 호출을 창 판으로 */
            UINT8 *at = (UINT8 *)(void *)b->fn + g_stub_pl[i].off - 4u;
            const INT64 rel = (INT64)(UINTN)g_stub_pl[i].win - (INT64)(UINTN)(at + 4);
            if ((UINT32)g_stub_pl[i].off < 5u || (UINT32)g_stub_pl[i].off > b->code_len || at[-1] != 0xE8u || rel != (INT64)(INT32)rel) continue;
            {   INT32 cur; __builtin_memcpy(&cur, at, 4);
                const UINT8 *tg = at + 4 + cur;                                    /* 그 proc 의 비창 판이 지금 표적일 때만 */
                const int z = stub2_proc_at(g_stub_pl[i].win);
                if (z < 0 || g_stub_proc[z].lo != g_stub_pl[i].win || tg != g_stub_proc[z].nw) continue; }
            __builtin_memcpy(at, &(INT32){ (INT32)rel }, 4); g_stub_undone++;
            continue;
        }
        if (!(t = stub2_find(b, (UINT64)(UINTN)b->fn + g_stub_pl[i].off, &q))) continue;
        if (t[q].il) {                                                             /* §inl — 인라인 접근 바이트를 다시 쓴다 (종류·폭에서 만든다) */
            (void)stub_inl_bytes((UINT8 *)(void *)b->fn + t[q].off - t[q].il, KW_KIND(t[q].kw), KW_WL(t[q].kw));
            g_stub_undone++; g_stub_iundo++;
            continue;
        }
        if (stub2_set_target(b, &t[q], stub2_win_target(&t[q]))) g_stub_undone++;
    }
    g_stub_pl_n = 0u;
}
/* §stkproc — 창 판 proc 안의 인라인 창 자리가 우리 사정으로 폴트했다 (mmu.c `win_vm_fault`): proc 은 안 고친다 — 블록이 부른 자리
 *   (반환 주소 = [exit_rsp−8] · proc 이 몇 겹이든 «바깥» 호출이다)가 짚는 proc 을 그 비창 판으로 바꿔 낀다.
 *   1 = 폴트 RIP 가 proc 안이었다 (자리 고침을 하지 마라) · 0 = 아니다. */
int jit_stkproc_win_fault(UINT64 rip)
{
    const stub2_proc_t *pp = (const stub2_proc_t *)0;
    jit_block_t *b;
    jit_vcpu_t *v;
    UINT64 bret;
    UINT8 *at;
    INT64 rel;
    int z;
    if (stub2_proc_at((const UINT8 *)(UINTN)rip) < 0) return 0;
    if (!jit_stub_on() || !g_jit_active_c || !(b = (jit_block_t *)jit_cur_block())) return 1;
    v = jit_vcpu_of(g_jit_active_c);
    bret = *(const UINT64 *)(UINTN)(v->exit_rsp - 8u);
    if (bret < (UINT64)(UINTN)b->fn + 5u || bret > (UINT64)(UINTN)b->fn + b->code_len) return 1;
    at = (UINT8 *)(UINTN)(bret - 4u);
    if (at[-1] != 0xE8u) return 1;
    {   INT32 cur; __builtin_memcpy(&cur, at, 4);
        const UINT8 *tg = at + 4 + cur;                                   /* 블록 자리가 지금 짚는 proc (바깥) — 그 창 판이어야 바꾼다 */
        if ((z = stub2_proc_at(tg)) >= 0 && g_stub_proc[z].lo == tg && g_stub_proc[z].win == tg) pp = &g_stub_proc[z];
        if (!pp) return 1; }
    rel = (INT64)(UINTN)pp->nw - (INT64)(UINTN)(at + 4);
    if (rel != (INT64)(INT32)rel) return 1;
    __builtin_memcpy(at, &(INT32){ (INT32)rel }, 4);
    g_stub_ppatched++;
    if (g_stub_pl_n < STUB2_PL_N) { g_stub_pl[g_stub_pl_n].b = b; g_stub_pl[g_stub_pl_n].off = (UINT16)(bret - (UINT64)(UINTN)b->fn); g_stub_pl[g_stub_pl_n].win = pp->win; g_stub_pl_n++; }
    else g_stub_pl_full++;
    return 1;
}
/* 느린 입구의 C — 짝 주소를 돌려준다 (짐은 vcpu 칸).  `lin` = 들어온 RSI (세그 실패면 상위 32 비트가 게이트 비트).  자리를 못 찾으면 치명. */
JIT_ABI UINT8 *jit_stub2_slow_c(UINT64 ret, UINT64 kw, UINT64 lin)
{
    JIT_XMM_GUARD();                                      /* §xmm-res — 번역 코드가 부르는 C 입구 */
    const unsigned kind = (unsigned)(kw >> 2), wl = (unsigned)(kw & 3u);
    const jit_block_t *b = jit_cur_block();
    unsigned q; UINT32 pk = 0;
    const jit_stssite_t *t = stub2_lookup(ret, &q);
    jit_vcpu_t *v = jit_vcpu_of(g_jit_active_c);
    {   /* 진단 — 비창 판정이 왜 빗나갔나 (C 로 같은 판정을 다시) */
        const tlb_ent_t *te = &g_tlb[TLB_IDX((UINT32)lin >> 12)];
        const UINT32 P = ((UINT32)lin + (1u << wl) - 1u) & ~0xFFFu;
        const BOOLEAN c3_ = t ? FL_C3(t[q].fl) : 0u;
        const UINT32 tag = (kind == ST_RD) ? (c3_ ? te->tag_ru : te->tag_rs) : (c3_ ? te->tag_wu : te->tag_ws);
        unsigned r = (((UINT32)lin ^ P) & ~0xFFFu) ? 0u : (tag == TLB_TAG_NONE) ? 1u : (tag == P) ? 2u
                   : (tag == (P | TLB_TAG_DEV)) ? ((te->wgen != g_pte_gen) ? 3u : 4u) : 5u;
        g_stub_why_slow[r]++;
        {   static int dn = -1;                                       /* 임시 진단 STUB2_WHY=<n> — 태그 없음 항목의 상태 */
            if (dn < 0) { const char *e = getenv("STUB2_WHY"); dn = e ? atoi(e) : 0; }
            if (r == 1u && dn > 0 && (g_stub_why_slow[1] & 0xFFFFu) == 0u) { dn--;
                serial_printf("[stub2-why] lin=%lx kind=%u c3=%u te: tag=%x valid=%u fast=%u acc=%u dirty=%u large=%u rw=%u us=%u host=%u region=%u frame=%x\n",
                              (UINT64)(UINT32)lin, kind, (unsigned)c3_, te->tag, te->valid, te->fast, te->accessed, te->dirty, te->large,
                              te->rw, te->us, te->hostpg != 0, te->region != 0, te->frame); } }
        if (((g_stub_why_slow[0] + g_stub_why_slow[1] + g_stub_why_slow[2] + g_stub_why_slow[3] + g_stub_why_slow[4] + g_stub_why_slow[5]) & 0xFFFFu) == 1u)
            engine_log("[jit] §stub2 느린 입구 까닭: 걸침 %lu · 태그 없음 %lu · RAM 맞음(?) %lu · 세대 낡음 %lu · 장치 맞음(?) %lu · 다른 페이지 %lu\n",
                          g_stub_why_slow[0], g_stub_why_slow[1], g_stub_why_slow[2], g_stub_why_slow[3], g_stub_why_slow[4], g_stub_why_slow[5]);
        if (r == 4u && te->hostpg && kind != ST_RD && t && jit_stub_on()) {   /* MMIO 판이 코드 페이지를 만났다 → SMC 판으로 */
            stub2_patch_site((jit_block_t *)b, t, q, 1u); g_stub_smcup++; }
    }
    if (!t) { serial_printf("[jit] ★§stub2: 느린 입구 — 자리 표에 없는 반환 주소 %lx\n", ret); jit_strict_die("§stub2", "느린 입구의 자리를 못 찾았다"); }
    g_stub_slowin[kind]++;
    {   const int fk = stub2_setup(&t[q], kind, wl, (lin >> 32) != 0u, &pk);   /* RSI 상위 = 게이트 비트 — 게이트 비창 스텁의 세그 실패 (TLB 항목을 안 세웠다) */
        v->stub_pk1 = pk;
        return stub2_twin(&t[q], (unsigned)fk, wl); }
}

/* 자기 수정 이탈의 C — k | 플래그 잔류<<16 | defer<<17 */
JIT_ABI UINT32 jit_stub2_smc_c(UINT64 ret)
{
    JIT_XMM_GUARD();                                      /* §xmm-res — 번역 코드가 부르는 C 입구 */
    unsigned q;
    const jit_stssite_t *t = stub2_lookup(ret, &q);
    if (!t) { serial_printf("[jit] ★§stub2: 자기 수정 이탈 — 자리 표에 없는 반환 주소 %lx\n", ret); jit_strict_die("§stub2", "자기 수정 이탈의 자리를 못 찾았다"); return 0u; }
    g_stub_smcexit++;
    return (UINT32)stub2_k(&t[q]) | ((t[q].ixb & 1u) ? (1u << 16) : 0u) | ((t[q].fl & 2u) ? (1u << 17) : 0u);
}

/* ══ VM #PF — 창 스텁 안의 폴트 (mmu.c `win_vm_fault` 가 부른다) ══
 *   −1 = 스텁 RIP 가 아니다 · 0 = 짝으로 돌렸다 · 1 = 자리를 못 찾았다 (치명).
 *   우리 사정(장치 · 코드 페이지 쓰기 · 프레임)이면 그 자리의 `call` 대상을 비창 스텁으로 바꿔 낀다 — RMW 는 앞·뒤 둘 다. */
int jit_stub2_fault(UINT64 *rip, UINT64 *rsp, UINT64 *r11, UINT64 *rdi, UINT64 rsi, int segfail, unsigned why)
{
    const UINT8 *p = (const UINT8 *)(UINTN)*rip;
    const jit_block_t *b;
    const jit_stssite_t *t; unsigned q, kind, wl, id;
    jit_vcpu_t *v;
    UINT64 ret;
    UINT32 pk = 0;
    if (!g_stub_base) return -1;
    if (p >= g_stub_base && p < g_stub_base + ST_NKIND * 3u * STUB2_SLOT) { id = (unsigned)(p - g_stub_base) / STUB2_SLOT; kind = id / 3u; wl = id % 3u; }
    else if (p >= g_stub_base + STUB2_GW_OFF && p < g_stub_base + STUB2_GW_OFF + 324u * STUB2_GW_SLOT) {
        id = (unsigned)(p - (g_stub_base + STUB2_GW_OFF)) / STUB2_GW_SLOT;   /* (((kind·3 + wl)·6 + seg)·3 + shape)·2 + stk */
        kind = id / 108u; wl = (id / 36u) % 3u;
    } else if (p >= g_stub_base + STUB2_GWC_OFF && p < g_stub_base + STUB2_GWC_OFF + 6u * STUB2_GWC_SLOT) {
        id = (unsigned)(p - (g_stub_base + STUB2_GWC_OFF)) / STUB2_GWC_SLOT; kind = id / 3u; wl = id % 3u;
    } else {
        /* §inl — 블록 안 인라인 자리: 폴트 RIP 로 자리 표를 찾고 (`off` = 접근 끝 · 접근 길이 5·6) «그 자리가 창 스텁을 불렀고 그 안에서
         *   폴트했다» 로 바꾼다 — 반환 주소(접근 끝)를 쌓으면 그 뒤는 스텁 폴트와 같은 길이다 (게이트 판도 `pop rcx` 뒤라 상태가 같다). */
        unsigned L_, q_;
        const jit_stssite_t *t_ = (const jit_stssite_t *)0;
        if (!jit_stub_on() || !g_jit_active_c || !(b = jit_cur_block())) return -1;
        if (p < (const UINT8 *)(const void *)b->fn || p >= (const UINT8 *)(const void *)b->fn + b->code_len) return -1;
        for (L_ = 5u; L_ <= 6u && !t_; L_++) {
            const jit_stssite_t *u_ = stub2_find(b, (UINT64)(UINTN)p + L_, &q_);
            if (u_ && u_[q_].il == L_) t_ = u_;
        }
        if (!t_) return -1;
        t = t_; q = q_;                                                  /* `stub2_find` 는 찾았을 때만 첨자를 쓴다 — 끝난 탐색의 것 */
        kind = KW_KIND(t[q].kw); wl = KW_WL(t[q].kw);
        *rsp -= 8u; *(UINT64 *)(UINTN)*rsp = (UINT64)(UINTN)p + t[q].il;
        g_stub_ifault++;
        goto site;
    }
    ret = *(const UINT64 *)(UINTN)*rsp;
    b = jit_cur_block();
    if (!g_jit_active_c || !(t = stub2_lookup(ret, &q))) {
        g_stub_badsite++;
        if (g_stub_badsite <= 4u) serial_printf("[jit] ★§stub2: 자리 표에 없는 반환 주소 %lx (블록 %x)\n", ret, b ? (UINT64)b->tag : 0ull);
        return 1;
    }
    if (KW_KIND(t[q].kw) != kind || KW_WL(t[q].kw) != wl) { g_stub_badsite++; return 1; }
site:
    v = jit_vcpu_of(g_jit_active_c);
    *rdi = (UINT64)(UINTN)&g_tlb[TLB_IDX((UINT32)rsi >> 12)];
    g_stub_faults[kind]++; g_stub_why[why & 15u]++;
    if (kind == ST_WR || kind == ST_RB) v->str_wval = *r11;                 /* 값 → STRWVAL (짝이 거기서 읽는다) */
    {   const int fk = stub2_setup(&t[q], kind, wl, segfail, &pk);
        if (fk != ST_RB) *r11 = pk;
        *rip = (UINT64)(UINTN)stub2_twin(&t[q], (unsigned)fk, wl); }
    if (why >= 8u && jit_stub_on()) {                                        /* 바꿔 끼우기 — 코드 페이지 쓰기면 SMC 판 */
        stub2_patch_site((jit_block_t *)b, t, q, why == 9u ? 1u : 0u);
    }
    return 0;
}
