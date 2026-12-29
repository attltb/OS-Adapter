/* ══ §smc-guard — 코드 페이지 보호 모델의 장부 (docs/cpu/DESIGN-SMC-PAGE-GUARD.md) ══════════════════════════════════
 *
 * 유일한 SMC 모델이다 (스탬프 모델은 2026-10-01 삭제).  코드가 있는 페이지는 TLB 가 쓰기 빠른 비트를 안 주고
 *   (`g_sg_protbits`, mmu.c `tlb_set_fast`) 쓰기 태그를 장치 표식으로 바꾼다 — 그 페이지의 쓰기는 생성 코드에선 장치 직행
 *   (`g_sg_region` → `sg_cp_write`), C·DSL 에선 일반 느린 길 → `dc_note_write` 로 와서 «쓴 뒤» `sg_note_write` 가 본다.
 *   겹친 블록은 §imm-patch 로 살리거나 무효화한다 (`sg_enforce_block`, jit.c).  도는 블록 자신을 덮은 쓰기는 `g_selfmod_hit`
 *   (지연판은 명령 끝 레시피 2)으로 그 명령까지 하고 나간다.
 *
 * 장부:
 *   `cover[gpa >> 4]`  16 B 칸과 겹치는 살아 있는 블록 수 (UINT16, 모든 게스트 RAM)
 *   (페이지의 마지막 진입 세대는 §page-exec 의 `g_cpw_pexec` 한 벌을 쓴다 — §6)
 *   코드 페이지 구조체  16 B 칸마다 링크 사슬 머리 · nblk · gen
 *   링크               (블록, 칸) 쌍 — 블록은 «덮는 칸마다» 링크 하나를 그 칸 사슬에 단다 (걸친 꼬리도 꼬리 페이지의 칸에)
 *   노드               블록 슬롯마다 하나 (노드 번호 = 캐시 슬롯, 체인 캐시 → 스텝 캐시 순) — 등록 때의 사실과 자기 링크
 *                      사슬을 든다 (블록 칸은 재번역이 덮으므로 은퇴가 거기에 기대면 안 된다)
 *
 * ★불변식: cover[c] = 칸 c 와 겹치는 «등록된» 블록 수 = 칸 c 사슬의 길이 · 등록된 블록 = 살아 있는 블록 (valid · 현 세대 ·
 *   RAM 안).  그래서 핸들러의 탐색은 쓴 칸(한두 개)의 사슬만 걷고, 걷는 노드 수가 정확히 cover 합이다.
 *   블록이 서는 자리(`sg_register`)와 죽는 모든 자리(`sg_retire`)가 이것을 지킨다.  `sg_retire` 는 두 번 불려도 된다.
 * ★세대 무효화(`++g_dc_gen`)는 블록을 하나씩 안 지운다 — 페이지 구조체의 세대가 다르면 «빈 것» 으로 보고 다음에 짚을 때
 *   (`sg_page` — 등록이 링크를 걸기 «전») 초기화한다.  은퇴는 링크마다 «그 페이지가 아직 내 세대인가» 를 보고, 그렇다면
 *   사슬에서 빼고 아니면 풀에만 돌려준다.  그 사이 남은 보호는 §6 이 첫 쓰기에서 놓는다 (낡은 페이지는 사슬을 안 걷는다).
 * 감사 `JIT_SMC_AUDIT=1` — 1 초마다 이 불변식과 «살아 있는 블록의 원본 바이트 = 지금 메모리» 를 대조하고 (어긋나면 죽는다),
 *   C 조회 진입마다 원본 = 메모리를 본다 (드라이버 적중은 안 지나므로 검증 판은 `JIT_LINK=0`). */

typedef struct {
    UINT32 head[256];            /* 16 B 칸마다 링크 사슬 머리 (링크 번호 + 1, 0 = 없음) — 사슬 길이 = cover[칸] */
    UINT32 nblk;                 /* 이 페이지에 링크를 둔 블록 수 (시작 몫 · 꼬리 몫 각각 1) */
    UINT32 gen;                  /* 초기화 때의 g_dc_gen */
    /* ★§sg-snap (11-30) — 덮인 칸 (cover > 0) 의 16 B 사본 = 메모리 = 그 칸 블록들의 원본.  칸이 처음 덮일 때 (`sg_link_range`)
     *   메모리에서 · 그 페이지 쓰기 알림을 처리한 뒤 (`sg_note_write` 3 단계) 쓴 칸을 다시 메모리에서.  쓰기 알림은 전부 여기를 지나므로
     *   (C 쓰기 · 장치 직행 · DMA · HV 더티 페이지) 사본은 «마지막으로 알린 메모리» 다.  페이지 통째 알림 (§hyb-dirty — HV 구간 뒤)
     *   은 덮인 칸만 사본과 대어 다른 칸 구간만 사슬을 걷는다 — 걷기 · 판정이 HV 코드 페이지 한 장에 ~15 µs 였다 (§5.18). */
    UINT8  snap[4096];
} sg_page_t;

/* 링크 — (블록, 칸) 쌍 하나.  칸 사슬은 양방향(빼기 O(1)), 블록의 링크들은 nnext 로 잇는다. */
typedef struct {
    UINT32 node;                 /* 블록 슬롯 (노드 번호) */
    UINT32 cell;                 /* 전역 칸 번호 (gpa >> 4) */
    UINT32 prev, next;           /* 칸 사슬 (링크 번호 + 1) */
    UINT32 nnext;                /* 같은 블록의 다음 링크 · 빈 풀 사슬 */
} sg_link_t;

typedef struct {
    UINT32 tag, n, tail_pg, gen; /* 등록 때의 블록 사실 */
    UINT32 links;                /* 이 블록의 링크 사슬 머리 (링크 번호 + 1) */
    UINT32 seen;                 /* 핸들러 한 번의 탐색에서 이미 본 블록 (칸 두 개에 걸친 블록을 두 번 안 센다) */
    UINT16 hb;                   /* 시작 페이지 몫 바이트 */
    UINT8  reg, straddle;
} sg_node_t;

static int         g_sg_on;                  /* 노브 — 비트 1 장부 · 2 감사 · 4 보호 + 기록 · 8 강제 */
static BOOLEAN sg_enforce_block(jit_block_t *b, UINT32 i0, UINT32 i1);   /* jit.c (§imm-patch 뒤) — 쓴 원본 첨자 [i0, i1] ·
                                                                          *   TRUE = 살렸다(같은 값 · 즉치만) · FALSE = 무효화했다 */
static BOOLEAN exact_bytes_same(const jit_block_t *b);   /* jit.c — 원본 트레일러 = 지금 메모리 */
static UINT32  sg_link_sweep(void);                      /* jit.c — 살아 있는 모든 체인 블록에 `jit_link_audit` (엣지 불변식) */
static UINT64      g_sg_e_inval, g_sg_e_imm, g_sg_stale;
static BOOLEAN     g_sg_ready, g_sg_failed;
static UINT16     *g_sg_cover;               /* [g_sg_ncell] */
static sg_page_t **g_sg_pages;               /* [g_sg_npg] — NULL = 코드 없음 */
static sg_node_t  *g_sg_nodes;               /* [g_jit_cache_n + JIT_STEP_CACHE_N] */
static sg_link_t  *g_sg_links;               /* 링크 풀 (번호로 짚는다 — 늘려도 번호는 그대로) */
static UINT32      g_sg_links_cap, g_sg_links_top, g_sg_links_free, g_sg_links_live, g_sg_links_max;
static UINT32      g_sg_npg, g_sg_ncell, g_sg_nnode, g_sg_wseq;
static UINT64      g_sg_reg, g_sg_ret, g_sg_skip, g_sg_pages_n, g_sg_resets;
static UINT32      g_sg_cover_max;
UINT32             g_sg_prot_npg;            /* `g_sg_protbits` 의 페이지 수 — `dc_note_write` (command.h) 가 부르기 전에 본다 */
UINT8             *g_sg_protbits;            /* [g_sg_npg/8] — 블록이 있는 페이지 (mmu.c `tlb_set_fast` 가 W 를 안 준다) */
/* ★§smc-blkcap — 쓰기가 블록을 «죽이는» 페이지 (즉치만 바꾼 쓰기는 §imm-patch 가 살리므로 안 센다).  그 페이지에서 시작하는
 *   블록은 호스트 코드 `g_sg_blkcap` 바이트 안에서 끊는다 — 고쳐 쓰는 코드(Heretic 의 opcode 패치)가 긴 블록 하나를 통째로 다시
 *   번역하게 하지 않는다.  ★«지금도» 죽이는 페이지만이다: `g_sg_killep[pg]` = 마지막으로 죽인 §page-exec 세대이고, 그 뒤
 *   `SG_KILL_HOT_EPOCHS` 세대가 지나면 상한이 풀린다 — 부팅 때 한 번 죽은 페이지(Win95 VMM)가 영영 짧은 블록으로 남으면
 *   유휴 루프가 홉마다 그 값을 낸다 (부팅 판 0.43 ↔ 상한 끔 0.50, 2026-10-12).  상한으로 실제로 끊긴 블록이 선 페이지는
 *   목록(`g_sg_cutpg`)에 올라 있다가, 식으면 경계에서 블록을 한 번 버려 다시 번역되게 한다 (`sg_slowpg_decay` — §win0 selfkill 의 창 금지도 같은 목록). */
#define SG_KILL_HOT_EPOCHS 20u
static UINT32     *g_sg_killep;
static UINT8      *g_sg_cutbits;             /* [g_sg_npg/8] — 상한으로 끊긴 블록이 선 페이지 (목록 중복 방지) */
static UINT32     *g_sg_cutpg, g_sg_cutn;    /* 그 페이지 목록 */
static UINT64      g_sg_decay_pages;
static UINT32      g_sg_blkcap = 1024u;
static BOOLEAN     g_sg_blkcap_env;          /* JIT_SMC_BLKCAP 를 줬다 — 스텁 판의 64 B 보다 앞선다 */
static UINT32      g_stub_blkcap = 4096u;   /* §stub-cap — 스텁 판의 일반 블록 부드러운 상한 (JIT_STUB_BLKCAP) */
static UINT64      g_sg_blkcap_cuts;
UINT8              g_sg_rec;                 /* 비트 4 — `dc_note_write` 가 `sg_note_write` 를 부른다 */
void              *g_sg_region;              /* 3b — 코드 페이지 쓰기의 장치 직행 영역 (강제 모드만) · mmu.c `tlb_set_fast` 가 단다 */
static UINT64      g_sg_d_writes, g_sg_d_same;   /* 3b 계수 — 장치 직행으로 온 쓰기 · 그중 값이 같아 무시한 것 */
static UINT64      g_sg_d_fast;              /* §sg-fast (jit.c) — 쓰기 썽크가 콜백 없이 끝낸 쓰기 (블록 없는 칸) */
/* 2 단계 계수 (보고마다 비운다) */
static UINT64      g_sg_w_calls, g_sg_w_c0, g_sg_w_hit, g_sg_w_fp, g_sg_w_visit, g_sg_w_big;
static UINT64      g_sg_w_size[5];           /* 폭 1 · 2 · 4 · 8 · 그 밖 (REP 런 · 벌크) */
static UINT32      g_sg_w_visit_max, g_sg_w_visit_max_s;   /* 탐색 최대 — 전체 · 작은 쓰기(≤ 8 B, 칸 ≤ 2) */
static UINT64      g_sg_w_visit_s, g_sg_w_n_s;
static UINT64      g_sg_prot_on, g_sg_prot_off;
static BOOLEAN     g_sg_snap_on = TRUE;      /* §sg-snap — JIT_SG_SNAP=0 = 페이지 통째 알림도 사슬을 다 걷는다 (대조축) */
static UINT64      g_sg_snap_pages, g_sg_snap_cells;

/* ── 3b — 코드 페이지 영역 콜백 (장치 직행 썽크가 부른다: 폭 1·2·4 · addr = gpa) ──
 * 쓰기: 옛 값과 같으면 아무것도 안 한다 · 다르면 저장하고 `dc_note_write` (스탬프 · §pte-watch · 핸들러 `sg_note_write` —
 *   규칙 한 벌) · 도는 블록 바이트를 덮었으면 `g_selfmod_hit` — 생성 코드가 직행 복귀 뒤에 보고 이 명령까지 하고 나간다
 *   (`jit_emit_res_end`).  읽기: RMW 의 읽기 반쪽이 쓰기 태그로 착지할 때 온다 — RAM 값을 그대로. */
JIT_ABI static UINT32 sg_cp_read(void *ctx, UINT32 addr, UINT32 size)
{
    (void)ctx;
    const UINT8 *p = guest_pages[addr >> 12] + (addr & 0xFFFu);
    return size == 1u ? *p : size == 2u ? *(const UINT16 *)p : *(const UINT32 *)p;
}
JIT_ABI static void sg_cp_write(void *ctx, UINT32 addr, UINT32 val, UINT32 size)
{
    (void)ctx;
    UINT8 *p = guest_pages[addr >> 12] + (addr & 0xFFFu);
    g_sg_d_writes++;
    if (size == 1u)      { if (*p == (UINT8)val) { g_sg_d_same++; return; } *p = (UINT8)val; }
    else if (size == 2u) { if (*(UINT16 *)p == (UINT16)val) { g_sg_d_same++; return; } *(UINT16 *)p = (UINT16)val; }
    else                 { if (*(UINT32 *)p == val) { g_sg_d_same++; return; } *(UINT32 *)p = val; }
    /* 강제 모드 — 스탬프는 아무도 안 본다 (머리 자검·드라이버·C 재검사가 없다).  남는 것은 §pte-watch 와 핸들러다.
     *   (C 쪽 쓰기는 여전히 `dc_note_write` 를 지나 스탬프도 오른다 — 무해하다.)  폭 ≤ 4 · 페이지 안이라 프레임은 하나다. */
    if (g_pte_framebits && (g_pte_framebits[addr >> 15] & (1u << ((addr >> 12) & 7)))) pte_watch_release(addr >> 12);
    if (g_ptw_bits && (g_ptw_bits[addr >> 15] & (1u << ((addr >> 12) & 7)))) ptw_note_write(addr, size);   /* §ptw */
    sg_note_write(addr, size);
    const jit_block_t *cb = jit_cur_block();
    if (cb) for (UINT32 i = 0; i < size; i++) if (jit_block_covers(cb, addr + i)) {
        g_selfmod_hit = TRUE;
        {   static UINT32 n_;                             /* smcflag 류 시험이 «이탈 경로를 탔다» 를 보는 줄 (상한) */
            if (n_++ < 16u) serial_printf("[selfmod] 장치 직행 — 블록 %08x 의 자기 바이트 %08x (+%u) · 스텁이 k 에서 떠난다\n",
                                          cb->tag, addr, size); }
        break;
    }
}

/* 할당 — 스탬프 배열이 서고(g_dc_maxline 확정) 블록 표가 선 뒤 첫 등록에서. */
static BOOLEAN sg_ensure(void)
{
    if (g_sg_ready) return TRUE;
    if (g_sg_failed || !g_dc_maxline || !g_jit_cache) return FALSE;
    {   const char *e = getenv("JIT_SG_SNAP"); g_sg_snap_on = !(e && e[0] == '0'); }   /* §sg-snap */
    g_sg_npg   = g_dc_maxline >> 5;              /* 128 B 줄 32 개 = 4 KB */
    g_sg_ncell = g_sg_npg << 8;                  /* 페이지마다 16 B 칸 256 개 */
    g_sg_nnode = g_jit_cache_n + JIT_STEP_CACHE_N;
    g_sg_links_cap = g_sg_nnode * 4u;
    g_sg_cover     = (UINT16 *)calloc(g_sg_ncell, sizeof *g_sg_cover);
    g_sg_pages     = (sg_page_t **)calloc(g_sg_npg, sizeof *g_sg_pages);
    g_sg_nodes     = (sg_node_t *)calloc(g_sg_nnode, sizeof *g_sg_nodes);
    g_sg_links     = (sg_link_t *)malloc((size_t)g_sg_links_cap * sizeof *g_sg_links);
    UINT8 *pb      = (UINT8 *)calloc((g_sg_npg + 7u) / 8u, 1);
    g_sg_killep    = (UINT32 *)calloc(g_sg_npg, sizeof *g_sg_killep);
    g_sg_cutbits   = (UINT8 *)calloc((g_sg_npg + 7u) / 8u, 1);
    g_sg_cutpg     = (UINT32 *)calloc(g_sg_npg, sizeof *g_sg_cutpg);
    {   const char *bc = getenv("JIT_SMC_BLKCAP");        /* §smc-blkcap — 바이트 (0 = 끔) */
        if (bc && *bc) { g_sg_blkcap = (UINT32)strtoul(bc, NULL, 0); g_sg_blkcap_env = TRUE; }
        {   const char *sb = getenv("JIT_STUB_BLKCAP");
            if (sb && *sb) g_stub_blkcap = (UINT32)strtoul(sb, NULL, 0); }
        serial_printf("[smc-guard] §smc-blkcap: 쓰기가 블록을 죽인 페이지의 블록 = %u B 안 (JIT_SMC_BLKCAP=%a)\n",
                      (UINT64)g_sg_blkcap, (UINT64)(UINTN)(bc ? bc : "-")); }
    if (!g_sg_cover || !g_sg_pages || !g_sg_nodes || !g_sg_links || !pb || !g_sg_killep || !g_sg_cutbits || !g_sg_cutpg) {
        g_sg_failed = TRUE;
        jit_strict_die("§smc-guard", "장부 할당 실패");
        return FALSE;
    }
    if (g_sg_on & 8) {                               /* 3b — 강제 모드의 코드 페이지 쓰기는 장치 직행으로 */
        g_sg_region = mmio_region_pseudo(sg_cp_read, sg_cp_write, NULL);
        if (!g_sg_region) { g_sg_failed = TRUE; jit_strict_die("§smc-guard", "코드 페이지 영역 할당 실패"); return FALSE; }
    }
    jit_tab_populate(g_sg_cover, (size_t)g_sg_ncell * sizeof *g_sg_cover);   /* §tab-populate */
    jit_tab_populate(g_sg_nodes, (size_t)g_sg_nnode * sizeof *g_sg_nodes);
    g_sg_prot_npg = g_sg_npg;
    g_sg_protbits = pb;                              /* 마지막에 공개 — mmu.c 가 NULL 이면 안 본다 */
    g_sg_ready = TRUE;
    if (g_sg_on & 4) g_sg_rec = 1;
    serial_printf("[smc-guard] 장부 섰다 — 페이지 %u · cover %u 칸 (%u KB) · 노드 %u · 링크 풀 %u%s\n",
                  g_sg_npg, g_sg_ncell, (g_sg_ncell * 2u) >> 10, g_sg_nnode, g_sg_links_cap,
                  (g_sg_on & 2) ? " · 감사 1 초마다" : "");
    return TRUE;
}

static inline UINT32 sg_node_ix(const jit_block_t *b)
{
    if (b >= g_jit_cache && b < g_jit_cache + g_jit_cache_n) return (UINT32)(b - g_jit_cache);
    return g_jit_cache_n + (UINT32)(b - g_jit_step_cache);
}

/* 2 단계 — 페이지 보호 걸기·풀기.  그 프레임을 든 TLB 항목을 죽여 다음 채움이 W 를 다시 판정하게 한다. */
static void sg_protect(UINT32 pg, BOOLEAN on)
{
    if (!(g_sg_on & 4)) return;
    UINT8 m = (UINT8)(1u << (pg & 7));
    BOOLEAN was = (g_sg_protbits[pg >> 3] & m) != 0;
    if (was == on) return;
    if (on) { g_sg_protbits[pg >> 3] |= m; g_sg_prot_on++; }
    else    { g_sg_protbits[pg >> 3] &= (UINT8)~m; g_sg_prot_off++; }
    tlb_flush_gpa(pg << 12);
}

/* 페이지 구조체 — 없으면 만들고, 세대가 낡았으면 «빈 것» 으로 초기화한다 (그 페이지의 cover 256 칸 포함).
 * ★초기화된 페이지의 사슬에 있던 링크(낡은 블록의 것)는 풀에 남는다 — 그 블록이 은퇴할 때 «페이지 세대가 내 세대가
 *   아니다» 를 보고 사슬은 안 건드리고 풀에만 돌려준다 (`sg_retire`). */
static sg_page_t *sg_page(UINT32 pg)
{
    sg_page_t *p = g_sg_pages[pg];
    if (!p) {
        p = (sg_page_t *)calloc(1, sizeof *p);
        if (!p) { jit_strict_die("§smc-guard", "페이지 구조체 할당 실패"); return NULL; }
        p->gen = g_dc_gen;
        g_sg_pages[pg] = p; g_sg_pages_n++;
        return p;
    }
    if (p->gen != g_dc_gen) {
        __builtin_memset(&g_sg_cover[pg << 8], 0, 256u * sizeof *g_sg_cover);
        __builtin_memset(p->head, 0, sizeof p->head);
        p->nblk = 0; p->gen = g_dc_gen;
        g_sg_resets++;
        sg_protect(pg, FALSE);
    }
    return p;
}

static UINT32 sg_link_alloc(void)
{
    UINT32 li;
    if (g_sg_links_free) { li = g_sg_links_free - 1u; g_sg_links_free = g_sg_links[li].nnext; }
    else {
        if (g_sg_links_top == g_sg_links_cap) {
            UINT32 nc = g_sg_links_cap * 2u;
            sg_link_t *nl = (sg_link_t *)realloc(g_sg_links, (size_t)nc * sizeof *nl);
            if (!nl) { jit_strict_die("§smc-guard", "링크 풀을 못 늘렸다"); return 0xFFFFFFFFu; }
            g_sg_links = nl; g_sg_links_cap = nc;
        }
        li = g_sg_links_top++;
    }
    if (++g_sg_links_live > g_sg_links_max) g_sg_links_max = g_sg_links_live;
    return li;
}
static inline void sg_link_free(UINT32 li) { g_sg_links[li].nnext = g_sg_links_free; g_sg_links_free = li + 1u; g_sg_links_live--; }

/* 칸 [lo, lo+n) 마다 링크를 하나씩 매단다 (cover 도 같이). */
static BOOLEAN sg_link_range(UINT32 ix, sg_node_t *nd, sg_page_t *p, UINT32 lo, UINT32 n)
{
    for (UINT32 c = lo >> 4, e = (lo + n - 1u) >> 4; c <= e; c++) {
        if (g_sg_cover[c] == 0xFFFFu) { jit_strict_die("§smc-guard", "cover 칸이 넘쳤다 (UINT16)"); return FALSE; }
        UINT32 li = sg_link_alloc();
        if (li == 0xFFFFFFFFu) return FALSE;
        sg_link_t *l = &g_sg_links[li];
        UINT32 *h = &p->head[c & 255u];
        l->node = ix; l->cell = c; l->prev = 0; l->next = *h;
        if (*h) g_sg_links[*h - 1u].prev = li + 1u;
        *h = li + 1u;
        l->nnext = nd->links; nd->links = li + 1u;
        if (!g_sg_cover[c]) __builtin_memcpy(&p->snap[(c & 255u) << 4], guest_pages[c >> 8] + ((c & 255u) << 4), 16u);   /* §sg-snap */
        if (++g_sg_cover[c] > g_sg_cover_max) g_sg_cover_max = g_sg_cover[c];
    }
    return TRUE;
}

/* 블록이 «죽는» 모든 자리에서 부른다 — 두 번 불려도 된다 (등록 표시로 판정).
 * 링크마다: 그 페이지가 아직 이 블록의 세대면 사슬에서 빼고 cover 를 내린다 · 이미 초기화됐으면 풀에만 돌려준다. */
static void sg_retire(const jit_block_t *b)
{
    g_blk_kill_ep++;                                  /* §gl-fast — 죽는 모든 자리가 여기를 지난다 */
    if (!g_sg_ready) return;
    UINT32 ix = sg_node_ix(b);
    __builtin_prefetch(&g_sg_nodes[ix], 1);          /* 은퇴는 번역 «전» 이다 — 번역 «뒤» 의 등록이 쓸 줄을 미리 당긴다 */
    if (!b->sg_reg) return;
    sg_node_t *nd = &g_sg_nodes[ix];
    ((jit_block_t *)b)->sg_reg = 0;
    if (!nd->reg) { jit_strict_die("§smc-guard", "블록은 등록됐다는데 노드는 아니다"); return; }
    nd->reg = 0; g_sg_ret++;
    for (UINT32 q = nd->links; q; ) {
        UINT32 li = q - 1u; sg_link_t *l = &g_sg_links[li]; q = l->nnext;
        sg_page_t *p = g_sg_pages[l->cell >> 8];
        if (p && p->gen == nd->gen) {
            if (l->prev) g_sg_links[l->prev - 1u].next = l->next; else p->head[l->cell & 255u] = l->next;
            if (l->next) g_sg_links[l->next - 1u].prev = l->prev;
            if (g_sg_cover[l->cell] == 0u) jit_strict_die("§smc-guard", "cover 칸이 0 아래로 (은퇴가 등록과 안 맞는다)");
            else g_sg_cover[l->cell]--;
        }
        sg_link_free(li);
    }
    nd->links = 0;
    {   sg_page_t *p = g_sg_pages[nd->tag >> 12];
        if (p && p->gen == nd->gen && --p->nblk == 0u) sg_protect(nd->tag >> 12, FALSE); }
    if (nd->straddle) {
        sg_page_t *p = g_sg_pages[nd->tail_pg >> 12];
        if (p && p->gen == nd->gen && --p->nblk == 0u) sg_protect(nd->tail_pg >> 12, FALSE);
    }
}

/* 블록이 «선» 두 자리(체인 캐시 · 스텝 캐시의 `valid = 1` 뒤)에서 부른다. */
static void sg_register(const jit_block_t *b)
{
    if (!sg_ensure()) return;
    UINT32 ix = sg_node_ix(b), pg = b->tag >> 12;
    sg_node_t *nd = &g_sg_nodes[ix];
    if (b->sg_reg) {                                 /* 죽는 자리 하나가 은퇴를 빠뜨렸다 (노드는 읽지 않는다 — 판정은 블록 칸) */
        if (g_sg_on & 2) jit_strict_die("§smc-guard", "등록된 슬롯에 새 블록이 섰다 (은퇴 누락)");
        sg_retire(b);
    }
    if (pg >= g_sg_npg) { g_sg_skip++; return; }     /* RAM 위 (플래시 별칭) — 쓰기로 안 바뀐다 */
    const UINT32 room = 0x1000u - (b->tag & 0xFFFu);
    const UINT32 hb   = (b->nbytes && b->nbytes < room) ? b->nbytes : (b->nbytes ? room : 1u);
    const BOOLEAN st  = (b->straddle && b->nbytes > hb && (b->tail_pg >> 12) < g_sg_npg);
    sg_page_t *p = sg_page(pg);
    if (!p) return;
    sg_page_t *tp = st ? sg_page(b->tail_pg >> 12) : (sg_page_t *)0;
    if (st && !tp) return;
    nd->tag = b->tag; nd->n = hb + (st ? b->nbytes - hb : 0u); nd->hb = (UINT16)hb;
    nd->tail_pg = st ? b->tail_pg : 0u; nd->straddle = (UINT8)st; nd->gen = g_dc_gen;
    nd->links = 0; nd->seen = 0;
    if (!sg_link_range(ix, nd, p, b->tag, hb)) return;
    p->nblk++;
    sg_protect(pg, TRUE);
    if (st) {
        if (!sg_link_range(ix, nd, tp, b->tail_pg, nd->n - hb)) return;
        tp->nblk++;
        sg_protect(b->tail_pg >> 12, TRUE);
    }
    nd->reg = 1; ((jit_block_t *)b)->sg_reg = 1; g_sg_reg++;
}

/* 강제 모드에서 이 블록을 «캐시해도 되나» — 쓰기가 핸들러를 거친다는 보장이 있나.  보호 못 한 블록(RAM 위 · 장부 등록 실패 ·
 *   걸친 꼬리가 RAM 위)은 스탬프도 없으니 쓰기를 영영 못 본다.  예외는 플래시 별칭: 바이트가 바뀌는 유일한 길
 *   (`sf_page_commit`)이 세대를 올린다 (`jit_block_revalidate` 의 규칙).  아니면 호출처가 «한 번 쓰고 버린다». */
static BOOLEAN sg_block_cacheable(const jit_block_t *b)
{
    if (sysflash_covers(b->tag)) return TRUE;
    if (!g_sg_ready || !g_sg_nodes[sg_node_ix(b)].reg) return FALSE;
    return !b->straddle || (b->tail_pg >> 12) < g_sg_npg;
}
static UINT64 g_sg_oneshot;                          /* 한 번 쓰고 버린 블록 (보호 못 하는 자리) */

/* `jit_flush_all` — 모든 블록이 죽는다: 장부를 통째로 비운다 (링크 풀도). */
static void sg_flush_all(void)
{
    if (!g_sg_ready) return;
    for (UINT32 pg = 0; pg < g_sg_npg; pg++) {
        sg_page_t *p = g_sg_pages[pg];
        if (!p) continue;
        __builtin_memset(&g_sg_cover[pg << 8], 0, 256u * sizeof *g_sg_cover);
        __builtin_memset(p->head, 0, sizeof p->head);
        p->nblk = 0; p->gen = g_dc_gen;
    }
    for (UINT32 i = 0; i < g_sg_nnode; i++) { g_sg_nodes[i].reg = 0; g_sg_nodes[i].links = 0; }
    for (UINT32 i = 0; i < g_jit_cache_n; i++) g_jit_cache[i].sg_reg = 0;
    for (UINT32 i = 0; i < JIT_STEP_CACHE_N; i++) g_jit_step_cache[i].sg_reg = 0;
    g_sg_links_top = 0; g_sg_links_free = 0; g_sg_links_live = 0;
    if (g_sg_on & 4) { __builtin_memset(g_sg_protbits, 0, (g_sg_npg + 7u) / 8u); tlb_flush_all(); }
}

/* ── 감사 (JIT_SMC_AUDIT=1) — 장부가 블록 표와 맞나.  세 가지:
 *   ① 살아 있는 블록(valid · 현 세대 · RAM 안)은 전부 등록돼 있고 등록 사실이 블록과 같다 (미등록 = 등록 자리 누락)
 *   ② 현 세대로 등록된 노드의 블록은 살아 있다 (누수 = 죽는 자리의 은퇴 누락)
 *   ③ 현 세대 페이지의 칸 사슬 — 링크가 제 칸·제 페이지에 있고, 양방향이 맞고, 블록이 그 칸과 겹치고, 사슬 길이 = cover,
 *      페이지의 블록 수 = nblk */
static void sg_audit(void)
{
    if (!g_sg_ready) return;
    UINT64 live = 0, bad_unreg = 0, bad_leak = 0, bad_cover = 0, bad_chain = 0;
    for (UINT32 i = 0; i < g_sg_nnode; i++) {
        const jit_block_t *b = (i < g_jit_cache_n) ? &g_jit_cache[i] : &g_jit_step_cache[i - g_jit_cache_n];
        const sg_node_t *nd = &g_sg_nodes[i];
        BOOLEAN alive = b->valid && b->gen == g_dc_gen && (b->tag >> 12) < g_sg_npg;
        BOOLEAN regd  = nd->reg && nd->gen == g_dc_gen;
        if (alive) {
            live++;
            if (!regd || nd->tag != b->tag) {
                if (bad_unreg++ < 4u) serial_printf("[smc-guard] ★미등록 블록 슬롯 %u tag=%08x valid=%u (노드 reg=%u tag=%08x)\n",
                                                    i, b->tag, b->valid, nd->reg, nd->tag);
            } else {   /* 링크 수 = 덮는 칸 수 · (강제) 원본 = 지금 메모리 */
                if (b->src_len && !exact_bytes_same(b)) {
                    g_sg_stale++;
                    if (g_sg_stale <= 4u) serial_printf("[smc-guard] ★낡은 블록이 살아 있다 — 슬롯 %u tag=%08x n=%u (원본 ≠ 메모리: 핸들러를 안 거친 쓰기)\n",
                                                        i, b->tag, b->nbytes);
                }
                UINT32 want = (((nd->tag & 15u) + nd->hb - 1u) >> 4) + 1u, got = 0;
                if (nd->straddle) want += ((nd->n - nd->hb - 1u) >> 4) + 1u;
                for (UINT32 q = nd->links; q && got <= want; q = g_sg_links[q - 1u].nnext) got++;
                if (got != want) bad_chain++;
            }
        } else if (regd) {
            if (bad_leak++ < 4u) serial_printf("[smc-guard] ★누수 — 죽은 블록이 등록돼 있다 슬롯 %u tag=%08x valid=%u gen=%u/%u\n",
                                               i, nd->tag, b->valid, b->gen, g_dc_gen);
        }
    }
    g_sg_wseq++;                                     /* ③ 의 «이 페이지에서 본 블록» 표시로 빌린다 */
    for (UINT32 pg = 0; pg < g_sg_npg; pg++) {
        const sg_page_t *p = g_sg_pages[pg];
        if (!p || p->gen != g_dc_gen) {
            if (!p) for (UINT32 c = 0; c < 256u; c++) if (g_sg_cover[(pg << 8) + c]) { bad_cover++; break; }
            continue;
        }
        UINT32 nb = 0; g_sg_wseq++;
        for (UINT32 k = 0; k < 256u; k++) {
            UINT32 len = 0, prev = 0, cell = (pg << 8) + k;
            for (UINT32 q = p->head[k]; q; prev = q, q = g_sg_links[q - 1u].next) {
                const sg_link_t *l = &g_sg_links[q - 1u];
                sg_node_t *nd = &g_sg_nodes[l->node];
                if (++len > g_sg_nnode || l->cell != cell || l->prev != prev || !nd->reg || nd->gen != g_dc_gen) { bad_chain++; break; }
                UINT32 lo = ((nd->tag >> 12) == pg) ? nd->tag : nd->tail_pg;
                UINT32 ln = ((nd->tag >> 12) == pg) ? nd->hb  : nd->n - nd->hb;
                if (cell < (lo >> 4) || cell > ((lo + ln - 1u) >> 4)) { bad_chain++; break; }
                if (nd->seen != g_sg_wseq) { nd->seen = g_sg_wseq; nb++; }
            }
            if (len != g_sg_cover[cell]) {
                if (bad_cover++ < 4u) serial_printf("[smc-guard] ★cover 불일치 페이지 %05x000 칸 %u: 장부 %u · 사슬 %u\n",
                                                    pg, k, g_sg_cover[cell], len);
            }
        }
        if (nb != p->nblk) bad_chain++;
    }
    serial_printf("[smc-guard] 감사: 살아 있는 블록 %lu · 코드 페이지 구조체 %lu · 등록 %lu · 은퇴 %lu · RAM 위 %lu · "
                  "페이지 초기화 %lu · cover 최대 %u · 링크 %u (최대 %u · 풀 %u) | 미등록 %lu · 누수 %lu · cover %lu · 사슬 %lu\n",
                  live, g_sg_pages_n, g_sg_reg, g_sg_ret, g_sg_skip, g_sg_resets, g_sg_cover_max,
                  g_sg_links_live, g_sg_links_max, g_sg_links_cap,
                  bad_unreg, bad_leak, bad_cover, bad_chain);
    /* ④ 엣지 — 살아 있는 블록의 엣지가 가리키는 블록은 살아 있고 목표 rip·jmp·in 사슬이 맞다.  강제 모드에서는 머리 자가 검사가
     *   없어서 «죽은 블록으로 직접 뛰지 않는다» 는 무효화의 엣지 되돌리기가 전부 지킨다 — 링크 감사의 규칙 그대로 (죽이는 대신
     *   어긋나면 거기서 죽는다). */
    UINT32 nswept = sg_link_sweep();
    serial_printf("[smc-guard] 감사 ④ 엣지: 살아 있는 체인 블록 %u 개 점검\n", nswept);
    if (bad_unreg || bad_leak || bad_cover || bad_chain) jit_strict_die("§smc-guard", "장부가 블록 표와 안 맞는다");
    if (g_sg_stale) jit_strict_die("§smc-guard", "강제 모드 — 낡은 블록이 살아 있다");
}

#define SG_CAND_MAX 4096u

/* ── §6 정리 정책 — 쉬는 코드 페이지를 놓는다 ──
 *   보호 페이지에 쓰기가 왔는데 그 페이지가 `SG_IDLE_EPOCHS` 세대(§page-exec 도장, 100 ms) 넘게 진입되지 않았으면 블록을 전부
 *   죽이고 보호를 푼다 (마지막 블록의 은퇴가 `sg_protect(pg, FALSE)` 를 부른다).  ★지금 도는 블록의 페이지(걸친 꼬리 포함)는
 *   놓지 않는다 — IF=0 인 채 페이지 안 링크로만 도는 루프는 도장이 낡을 수 있다.  대가: 쉬던 코드가 다시 돌면 재번역. */
#define SG_IDLE_EPOCHS 10u
static BOOLEAN sg_page_idle(UINT32 pg);      /* jit.c — §page-exec 도장으로 판정 */
static void    sg_kill_block(jit_block_t *b);   /* jit.c */
static UINT64  g_sg_rel_pages, g_sg_rel_blocks;
/* 페이지의 블록을 전부 죽인다 (§6 놓기 · §smc-blkcap 식음).  지금 도는 블록의 페이지면 손대지 않고 FALSE. */
static BOOLEAN sg_kill_page_blocks(UINT32 pg, UINT32 *nkilled)
{
    const jit_block_t *cb = jit_cur_block();
    if (cb && ((cb->tag >> 12) == pg || (cb->straddle && (cb->tail_pg >> 12) == pg))) return FALSE;
    sg_page_t *p = g_sg_pages[pg];
    UINT32 n = 0;
    static UINT32 nodes[SG_CAND_MAX];
    if (p && p->gen == g_dc_gen) {
        g_sg_wseq++;
        for (UINT32 k = 0; k < 256u; k++)
            for (UINT32 q = p->head[k]; q; q = g_sg_links[q - 1u].next) {
                UINT32 ix = g_sg_links[q - 1u].node;
                if (g_sg_nodes[ix].seen == g_sg_wseq) continue;
                g_sg_nodes[ix].seen = g_sg_wseq;
                if (n == SG_CAND_MAX) { jit_strict_die("§smc-guard", "놓을 페이지의 블록이 후보 칸을 넘었다"); return FALSE; }
                nodes[n++] = ix;
            }
        for (UINT32 i = 0; i < n; i++) {               /* 사슬을 다 모은 «뒤» 에 죽인다 — 걷는 동안 빼면 안 된다 */
            if (!g_sg_nodes[nodes[i]].reg) continue;
            sg_kill_block((nodes[i] < g_jit_cache_n) ? &g_jit_cache[nodes[i]] : &g_jit_step_cache[nodes[i] - g_jit_cache_n]);
        }
        if (p->nblk) { jit_strict_die("§smc-guard", "페이지를 놓았는데 블록이 남았다 (장부가 안 맞는다)"); return FALSE; }
    }
    *nkilled = n;
    return TRUE;
}
static BOOLEAN sg_release_page(UINT32 pg)
{
    UINT32 n = 0;
    if (!sg_kill_page_blocks(pg, &n)) return FALSE;
    sg_protect(pg, FALSE);                              /* 블록이 없던 페이지(세대가 낡은 구조체)도 — 이미 풀렸으면 아무 일도 안 한다 */
    g_sg_rel_pages++; g_sg_rel_blocks += n;
    return TRUE;
}

/* ── 2 단계 핸들러 (기록만) — `dc_note_write` 가 부른다 (command.h).  RAM 에 쓴 «뒤» 다.  페이지 조각마다 본다. ── */
void sg_note_write(UINT32 gpa, UINT32 size)
{
    if (!g_sg_ready || !size) return;
    UINT32 end = gpa + size;                          /* exclusive */
    while (gpa < end) {
        UINT32 pg = gpa >> 12, pend = ((gpa | 0xFFFu) + 1u < end) ? (gpa | 0xFFFu) + 1u : end;
        if (pg < g_sg_npg && (g_sg_protbits[pg >> 3] & (1u << (pg & 7)))) {
            if (sg_page_idle(pg) && sg_release_page(pg)) { gpa = pend; continue; }   /* §6 — 쉬는 페이지: 놓았다 (쓰기는 이미 RAM 에) */
            UINT32 n = pend - gpa;
            if (n == 4096u && g_sg_snap_on) {                  /* §sg-snap — 페이지 통째: 덮인 칸 중 사본과 다른 구간만 */
                sg_page_t *sp = g_sg_pages[pg];
                if (sp && sp->gen == g_dc_gen) {
                    const UINT8 *mem = guest_pages[pg];
                    const UINT16 *cv = &g_sg_cover[pg << 8];
                    BOOLEAN whole = FALSE;
                    g_sg_snap_pages++;
                    for (UINT32 c = 0; c < 256u; ) {
                        if (!cv[c] || !__builtin_memcmp(mem + (c << 4), sp->snap + (c << 4), 16u)) { c++; continue; }
                        UINT32 c1 = c;
                        while (c1 + 1u < 256u && cv[c1 + 1u] && __builtin_memcmp(mem + ((c1 + 1u) << 4), sp->snap + ((c1 + 1u) << 4), 16u)) c1++;
                        g_sg_snap_cells += c1 - c + 1u;
                        /* ★every cell covered and changed: the run is the whole page — sg_note_write(…, 4096) would come
                         * back here forever (12-07 윈도우: Q2 ref_gl 적재 → 8 MB 스택 넘침).  The page goes to 3 단계 below. */
                        if (c == 0 && c1 == 255u) { whole = TRUE; break; }
                        sg_note_write((pg << 12) | (c << 4), (c1 - c + 1u) << 4);   /* 아래 3 단계 — 사본도 거기서 고친다 */
                        if (!(g_sg_protbits[pg >> 3] & (1u << (pg & 7)))) break;     /* 그 처리가 페이지를 놓았다 */
                        c = c1 + 1u;
                    }
                    if (!whole) { gpa = pend; continue; }
                }
            }
            g_sg_w_calls++;
            g_sg_w_size[n == 1u ? 0 : n == 2u ? 1 : n == 4u ? 2 : n == 8u ? 3 : 4]++;
            if (((gpa & 15u) + n) > 16u) g_sg_w_big++;              /* 칸 두 개 이상 */
            UINT32 csum = 0;
            for (UINT32 c = gpa >> 4, ce = (pend - 1u) >> 4; c <= ce; c++) csum += g_sg_cover[c];
            if (!csum) g_sg_w_c0++;                               /* 2 단계 — O(1) 로 끝나는 몫 */
            else {                                                /* 3 단계 — 쓴 칸의 사슬만 걷는다 (무효화는 안 한다) */
                const sg_page_t *p = g_sg_pages[pg];
                UINT32 off = gpa & 0xFFFu, offe = off + n - 1u, visit = 0, hits = 0, ncand = 0;
                static UINT32 cand[SG_CAND_MAX], cand_i0[SG_CAND_MAX], cand_i1[SG_CAND_MAX];   /* 강제 — 사슬을 걷는 동안 빼면 안 되므로 모았다가 처리 */
                g_sg_wseq++;
                for (UINT32 k = off >> 4; k <= (offe >> 4); k++)
                    for (UINT32 q = p->head[k]; q; q = g_sg_links[q - 1u].next) {
                        UINT32 ix = g_sg_links[q - 1u].node;
                        sg_node_t *nd = &g_sg_nodes[ix];
                        /* ★걸은 수는 cover 합을 넘을 수 없다 — 넘으면 사슬이 깨졌다 (고리면 여기서 끝나지 않는다: 멈춤 대신 보이는 실패로) */
                        if (++visit > csum) { jit_strict_die("§smc-guard", "칸 사슬이 cover 보다 길다 (사슬 깨짐)"); return; }
                        if (nd->seen == g_sg_wseq) continue;          /* 칸 두 개에 걸친 블록 — 이미 봤다 */
                        nd->seen = g_sg_wseq;
                        const BOOLEAN head_ = ((nd->tag >> 12) == pg);
                        UINT32 lo = head_ ? (nd->tag & 0xFFFu) : 0u;
                        UINT32 hi = head_ ? lo + nd->hb - 1u : nd->n - nd->hb - 1u;
                        UINT32 base = head_ ? 0u : nd->hb;          /* 블록 원본 첨자의 기준 */
                        if (lo <= offe && off <= hi) {
                            hits++;
                            if (ncand < SG_CAND_MAX) {
                                cand_i0[ncand] = base + (off > lo ? off : lo) - lo;
                                cand_i1[ncand] = base + (offe < hi ? offe : hi) - lo;
                                cand[ncand++] = ix;
                            }
                        }
                    }
                g_sg_w_visit += visit; if (visit > g_sg_w_visit_max) g_sg_w_visit_max = visit;
                if (n <= 8u) { g_sg_w_visit_s += visit; g_sg_w_n_s++; if (visit > g_sg_w_visit_max_s) g_sg_w_visit_max_s = visit; }
                if (ncand == SG_CAND_MAX) jit_strict_die("§smc-guard", "한 쓰기의 겹친 블록이 후보 칸을 넘었다");
                for (UINT32 i = 0; i < ncand; i++) {
                    jit_block_t *bb = (cand[i] < g_jit_cache_n) ? &g_jit_cache[cand[i]] : &g_jit_step_cache[cand[i] - g_jit_cache_n];
                    if (!g_sg_nodes[cand[i]].reg) continue;       /* 앞 후보 처리 중에 이미 빠졌다 */
                    if (sg_enforce_block(bb, cand_i0[i], cand_i1[i])) g_sg_e_imm++;
                    else { g_sg_e_inval++; win_note_selfkill(pg); }
                }
                if (hits) g_sg_w_hit++; else g_sg_w_fp++;
                {   /* §sg-snap — 쓴 칸의 사본을 지금 메모리로 (덮였든 아니든 — 안 덮인 칸은 덮일 때 다시 복사한다) */
                    sg_page_t *sp = g_sg_pages[pg];
                    if (sp && sp->gen == g_dc_gen) {
                        const UINT32 c0 = off >> 4, c1 = offe >> 4;
                        __builtin_memcpy(sp->snap + (c0 << 4), guest_pages[pg] + (c0 << 4), (c1 - c0 + 1u) << 4);
                    }
                }
            }
        }
        gpa = pend;
    }
}

static void sg_report(void)
{
    UINT32 npg = 0;
    for (UINT32 pg = 0; pg < g_sg_npg; pg++) {
        const sg_page_t *p = g_sg_pages[pg];
        if (p && p->gen == g_dc_gen && p->nblk) npg++;
    }
    UINT64 c3 = g_sg_w_hit + g_sg_w_fp;
    serial_printf("[smc-guard] 기록: 보호 페이지 쓰기 %lu = 칸 0 %lu + 칸>0 %lu (겹침 %lu · 거짓 양성 %lu · 탐색 평균 %lu.%lu 최대 %u) · "
                  "폭 1/2/4/8/그밖 %lu/%lu/%lu/%lu/%lu · 칸 걸침 %lu | 보호 켬 %lu 끔 %lu · "
                  "코드 페이지 %u · 링크 %u (최대 %u) · 작은 쓰기 탐색 %lu 건 평균 %lu.%lu 최대 %u · 강제: 무효화 %lu 즉치 갱신 %lu · "
                  "직행 %lu (같은 값 %lu) · 직행 앞 빠른 길 %lu · §6 놓은 페이지 %lu (블록 %lu) · 한 번 쓰고 버림 %lu\n",
                  g_sg_w_calls, g_sg_w_c0, c3, g_sg_w_hit, g_sg_w_fp,
                  c3 ? g_sg_w_visit / c3 : 0, c3 ? (g_sg_w_visit * 10 / c3) % 10 : 0, g_sg_w_visit_max,
                  g_sg_w_size[0], g_sg_w_size[1], g_sg_w_size[2], g_sg_w_size[3], g_sg_w_size[4], g_sg_w_big,
                  g_sg_prot_on, g_sg_prot_off, npg, g_sg_links_live, g_sg_links_max,
                  g_sg_w_n_s, g_sg_w_n_s ? g_sg_w_visit_s / g_sg_w_n_s : 0, g_sg_w_n_s ? (g_sg_w_visit_s * 10 / g_sg_w_n_s) % 10 : 0,
                  g_sg_w_visit_max_s, g_sg_e_inval, g_sg_e_imm, g_sg_d_writes, g_sg_d_same, g_sg_d_fast, g_sg_rel_pages, g_sg_rel_blocks, g_sg_oneshot);
    g_sg_w_calls = g_sg_w_c0 = g_sg_w_hit = g_sg_w_fp = g_sg_w_visit = g_sg_w_big = 0; g_sg_w_visit_max = 0;
    g_sg_w_visit_s = g_sg_w_n_s = 0; g_sg_w_visit_max_s = 0;
    g_sg_e_inval = g_sg_e_imm = 0; g_sg_d_writes = g_sg_d_same = g_sg_d_fast = 0; g_sg_rel_pages = g_sg_rel_blocks = 0;
    for (unsigned i = 0; i < 5u; i++) g_sg_w_size[i] = 0;
    g_sg_prot_on = g_sg_prot_off = 0;
}
static void sg_audit_fire(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    if (g_sg_on & 2) sg_audit();
    if (g_sg_on & 4) sg_report();
}
