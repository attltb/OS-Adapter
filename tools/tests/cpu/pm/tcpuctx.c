/*
 * tools/tests/cpu/pm/tcpuctx.c — CR3 «맥락» 사이의 무효화 (KNOWN-ANSWER 자기검사)
 *
 * 무엇을 무는가: JIT 는 CR3 값마다 게스트 선형 창을 따로 두고, 값이 바뀌는 MOV CR3 에서 창을 «바꿔 끼운다»
 *   (§win-ctx, mmu.c `tlb_cr3_switch`).  안 도는 맥락의 창이 낡지 않게 하는 것은 PD/PT 프레임 감시다 (§ptw):
 *     · 안 도는 맥락의 PTE/PDE 쓰기  → 그 자리에서 그 맥락의 창에서 뗀다 (`ptw_kill_other`)
 *     · 지금 맥락의 쓰기              → 대기 · 맥락을 떠날 때 그 창에 치른다 (`ptw_pend_apply`)
 *     · 같은 값 MOV CR3 · INVLPG      → 대기만 · 그 페이지만 (`tlb_cr3_reload` · `tlb_invlpg_page`)
 *   EMM386·Win95·Doom2 같은 실제 장면은 이 갈래를 못 문다 — 안 도는 맥락의 쓰기가 같은 값의 되쓰기였다.
 *
 * 정답은 아키텍처다: MOV CR3(값이 바뀌든 아니든)는 비전역 TLB 항목을 전부 버리고, INVLPG 는 그 페이지를 버린다.
 *   ∴ 각 단계의 «CR3 를 싣고 나서 읽은 값» 은 그 순간의 페이지 표가 정한다 — HV(실 CPU)도 같은 답을 내야 한다
 *   (캠페인은 두 레그 다 자기검사로 돌린다: 골든이 이 시험의 정답을 실기로 검산한다).
 *   ★쓰기 «직후·비우기 전» 의 읽기는 정답이 없다 (낡은 변환을 써도 된다) — 그 자리는 안 본다.
 *
 * 배치 (PM16 + 페이징, CPL0, 낮은 4 MB 항등):
 *   PD_A → PT_A (L → R0, 마커 MA)          PD_B → PT_B (L → R1/R2, 마커 M1/M2)
 *   단계마다 `mov cr3` 를 SMC 한 줄로 내고, L 은 `mov eax,[L]` 한 줄로 읽는다 (창 길).
 * 출력: 단계마다 `[testcpu] <tag> pass|FAIL got= want=` · `[testcpu] selfcheck P=.. F=..` · `[testcpu] end`.
 */
#include "testcpu_common.h"
#include "pm_entry.h"

#define SEL_CODE16 0x08
#define SEL_DATA16 0x10
static unsigned char  g_gdt[8 * 4];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;

/* 페이지 아홉 + 정렬 여유: 0 PD_A · 1 PD_B · 2 PT_A · 3 PT_B · 4 R0 · 5 R1 · 6 R2 · 7 L · 8 PT_C */
#define NPG 9
static unsigned char  g_pages[(NPG + 1) * 4096u];
static unsigned long  g_pg_lin[NPG];
static unsigned short g_pg_off[NPG];
enum { P_PDA, P_PDB, P_PTA, P_PTB, P_R0, P_R1, P_R2, P_L, P_PTC };
static unsigned short g_l_idx;

static unsigned short g_pfvec, g_pferr, g_pfresume;
static unsigned long  g_cr2;
static unsigned char  g_pmhandler[1024];
static unsigned short g_hoff[32];
static unsigned char  g_pgon[40], g_pgoff[16];
static unsigned char  g_stub[96];
static unsigned char  g_code[32];
static unsigned long  g_res;

#define MA 0xA0A0A0A1ul
#define M1 0xB1B1B1B2ul
#define M2 0xC2C2C2C3ul

typedef struct { const char *tag; } step_t;
static const step_t g_steps[] = {
    { "a_first" },      /* CR3=A → MA (대조군 — 맥락 A 의 창이 선다) */
    { "b_first" },      /* CR3=B → M1 (대조군 — 맥락 B 의 창이 선다) */
    { "a_back" },       /* CR3=A → MA (있던 맥락으로 돌아온다) */
    { "pte_other" },    /* A 에서 B 의 PTE[L]=R2 → CR3=B → M2   (안 도는 맥락의 PTE 쓰기) */
    { "pend_leave" },   /* B 에서 자기 PTE[L]=R1 → CR3=A → CR3=B → M1   (떠날 때 치르는 대기) */
    { "reload_same" },  /* B 에서 PTE[L]=R2 → 같은 값 CR3 → M2 */
    { "pde_other" },    /* A 에서 B 의 PDE[0]=PT_A → CR3=B → MA   (안 도는 맥락의 PDE 쓰기 · 공유 PT) */
    { "pde_leave" },    /* B 에서 자기 PDE[0]=PT_B → CR3=A → CR3=B → M2   (PDE 대기를 떠날 때) */
    { "invlpg_pg" },    /* B 에서 PTE[L]=R1 → INVLPG [L] → M1 */
    /* ★§shadow-pt — 같은 맥락에서 PDE[0] 를 두 PT 사이로 바꾼다 (Win95 VMM 의 V86 아래쪽 4 MB 꼴).  창은 바뀌기 전 PT 를 «보관» 했다가
     *   PDE 가 돌아오면 다시 붙인다 — 보관 중 그 PT 의 PTE 쓰기 · 대기 중이던 PTE 쓰기가 다시 붙인 뒤에 보여야 한다. */
    { "flip_base" },    /* CR3=A (PDE0=PT_A) → MA */
    { "flip_to_c" },    /* PDE0=PT_C (L → R1) · 같은 값 CR3 → M1 */
    { "flip_back" },    /* PDE0=PT_A · 같은 값 CR3 → MA   (보관 PT 를 다시 붙인다) */
    { "parked_pte" },   /* PT_C 로 바꾼 동안 PT_A 의 PTE[L]=R2 → PDE0=PT_A · CR3 → M2   (보관 중 PTE 쓰기) */
    { "pend_park" },    /* PT_A 의 PTE[L]=R0 (대기) 와 PDE0=PT_C 를 한 CR3 에 → M1 */
    { "pend_back" },    /* PDE0=PT_A · CR3 → MA   (보관 직전에 대기를 치렀어야 한다) */
    { "fill_pend" },    /* PDE0=PT_C 뒤 비우기 전에 읽고 (안 본다) · CR3 → M1   (대기 중 채움) */
    { "fill_back" },    /* PDE0=PT_A · CR3 → MA */
    { "pge_flush" },    /* PTE[L]=R1 · CR4.PGE 껐다 켬 (전역 비우기 · CR3 없음) → M1   (§pge-reload) */
};
#define NSTEPS (int)(sizeof(g_steps) / sizeof(g_steps[0]))
static unsigned long  g_got[NSTEPS], g_want[NSTEPS];

static void run_code(int n) { g_code[n] = 0xC3; ((void (*)(void))(void *)g_code)(); }
static void set_cr3(unsigned long pd)
{
    int n = 0;
    g_code[n++] = 0x66; g_code[n++] = 0xB8; w32(&g_code[n], pd); n += 4;   /* mov eax,pd */
    g_code[n++] = 0x0F; g_code[n++] = 0x22; g_code[n++] = 0xD8;            /* mov cr3,eax */
    run_code(n);
}
static unsigned long read_l(void)
{
    int n = 0;
    g_res = 0;
    g_code[n++] = 0x66; g_code[n++] = 0xA1; w16(&g_code[n], g_pg_off[P_L]); n += 2;              /* mov eax,[L] */
    g_code[n++] = 0x66; g_code[n++] = 0xA3; w16(&g_code[n], (unsigned)(void *)&g_res); n += 2;   /* mov [g_res],eax */
    run_code(n);
    return g_res;
}
static void invlpg_l(void)
{
    int n = 0;
    g_code[n++] = 0xBB; w16(&g_code[n], g_pg_off[P_L]); n += 2;            /* mov bx,L */
    g_code[n++] = 0x0F; g_code[n++] = 0x01; g_code[n++] = 0x3F;            /* invlpg [bx] */
    run_code(n);
}
static void pge_toggle(void)
{
    int n = 0;
    g_code[n++] = 0x0F; g_code[n++] = 0x20; g_code[n++] = 0xE0;                                  /* mov eax,cr4 */
    g_code[n++] = 0x66; g_code[n++] = 0x35; w32(&g_code[n], 0x80ul); n += 4;                     /* xor eax,PGE */
    g_code[n++] = 0x0F; g_code[n++] = 0x22; g_code[n++] = 0xE0;                                  /* mov cr4,eax */
    g_code[n++] = 0x66; g_code[n++] = 0x35; w32(&g_code[n], 0x80ul); n += 4;
    g_code[n++] = 0x0F; g_code[n++] = 0x22; g_code[n++] = 0xE0;                                  /* PGE 원래대로 */
    run_code(n);
}
static unsigned char *pg(int i) { return (unsigned char *)g_pg_off[i]; }
static void set_pte(int pt, int frame) { w32(&pg(pt)[(unsigned)g_l_idx * 4], g_pg_lin[frame] | 0x63ul); }
static void set_pde0(int pd, int pt)   { w32(&pg(pd)[0], g_pg_lin[pt] | 0x23ul); }
static void put_marker(int frame, unsigned long m) { w32(pg(frame), m); }
/* 단계 기록 — 한 번 더 읽어 같은지도 본다 (첫 읽기가 창을 채우고 둘째가 그 창을 탄다) */
static void step(int i, unsigned long want)
{
    unsigned long a = read_l(), b = read_l();
    g_got[i] = (a == b) ? a : (a ^ 0x80000000ul);   /* 두 읽기가 갈리면 정답이 될 수 없는 값으로 */
    g_want[i] = want;
}

void run_suite(void)
{
    int i;
    unsigned long pda = g_pg_lin[P_PDA], pdb = g_pg_lin[P_PDB];
    for (i = 0; i < 1024; i++) {
        w32(&pg(P_PTA)[i * 4], ((unsigned long)i << 12) | 0x63ul);        /* 항등, A+D */
        w32(&pg(P_PTB)[i * 4], ((unsigned long)i << 12) | 0x63ul);
        w32(&pg(P_PTC)[i * 4], ((unsigned long)i << 12) | 0x63ul);
        w32(&pg(P_PDA)[i * 4], 0);
        w32(&pg(P_PDB)[i * 4], 0);
    }
    set_pde0(P_PDA, P_PTA);
    set_pde0(P_PDB, P_PTB);
    put_marker(P_R0, MA); put_marker(P_R1, M1); put_marker(P_R2, M2);
    set_pte(P_PTA, P_R0);
    set_pte(P_PTB, P_R1);
    set_pte(P_PTC, P_R1);
    pm_build_pg(g_pgon, g_pgoff, pda);
    ((void (*)(void))(void *)g_pgon)();                                    /* CR3 = A, 페이징 켬 */

    step(0, MA);                                                           /* a_first */
    set_cr3(pdb); step(1, M1);                                             /* b_first */
    set_cr3(pda); step(2, MA);                                             /* a_back */
    set_pte(P_PTB, P_R2); (void)read_l();                                  /* A 에서 B 의 PTE (A 의 읽기는 MA 그대로) */
    set_cr3(pdb); step(3, M2);                                             /* pte_other */
    set_pte(P_PTB, P_R1);                                                  /* B 에서 자기 PTE — 비우기 전 읽기는 안 본다 */
    set_cr3(pda); (void)read_l(); set_cr3(pdb); step(4, M1);               /* pend_leave */
    set_pte(P_PTB, P_R2); set_cr3(pdb); step(5, M2);                       /* reload_same */
    set_cr3(pda); (void)read_l();
    set_pde0(P_PDB, P_PTA);                                                /* A 에서 B 의 PDE — B 가 A 의 PT 를 같이 쓴다 */
    set_cr3(pdb); step(6, MA);                                             /* pde_other */
    set_pde0(P_PDB, P_PTB);                                                /* B 에서 자기 PDE */
    set_cr3(pda); (void)read_l(); set_cr3(pdb); step(7, M2);               /* pde_leave */
    set_pte(P_PTB, P_R1); invlpg_l(); step(8, M1);                         /* invlpg_pg */

    /* §shadow-pt — 맥락 A 안에서 PDE[0] 교체 (PT_A 는 L → R0 그대로) */
    set_cr3(pda); step(9, MA);                                             /* flip_base */
    set_pde0(P_PDA, P_PTC); set_cr3(pda); step(10, M1);                    /* flip_to_c */
    set_pde0(P_PDA, P_PTA); set_cr3(pda); step(11, MA);                    /* flip_back */
    set_pde0(P_PDA, P_PTC); set_cr3(pda); (void)read_l();                  /* PT_A 보관 */
    set_pte(P_PTA, P_R2);                                                  /* 보관된 PT 의 PTE */
    set_pde0(P_PDA, P_PTA); set_cr3(pda); step(12, M2);                    /* parked_pte */
    set_pte(P_PTA, P_R0);                                                  /* 붙은 PT 의 PTE — 대기 */
    set_pde0(P_PDA, P_PTC); set_cr3(pda); step(13, M1);                    /* pend_park */
    set_pde0(P_PDA, P_PTA); set_cr3(pda); step(14, MA);                    /* pend_back */
    set_pde0(P_PDA, P_PTC); (void)read_l(); set_cr3(pda); step(15, M1);    /* fill_pend */
    set_pde0(P_PDA, P_PTA); set_cr3(pda); step(16, MA);                    /* fill_back */
    set_pte(P_PTA, P_R1); pge_toggle(); step(17, M1);                      /* pge_flush */

    /* 제자리 — A 로 돌아가 L 을 항등으로 되돌리고 페이징을 끈다 */
    set_cr3(pda);
    set_pte(P_PTA, P_L);
    invlpg_l();
    ((void (*)(void))(void *)g_pgoff)();
}

static void build_tables(void)
{
    int i;
    unsigned long base;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul, 0x92, 0x00);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_hoff[i], SEL_CODE16, 0x86);
    base = (g_linbase + (unsigned)(void *)g_pages + 0xFFFul) & ~0xFFFul;
    for (i = 0; i < NPG; i++) {
        g_pg_lin[i] = base + (unsigned long)i * 4096ul;
        g_pg_off[i] = (unsigned short)(g_pg_lin[i] - g_linbase);
    }
    g_l_idx = (unsigned short)(g_pg_lin[P_L] >> 12);
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}

void main(void)
{
    int i, P = 0, F = 0;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    (void)in_word(DBG_IODEBUG);                  /* 실행 모드 — 이 시험은 모드가 하나다 */

    pm_build_handlers(g_pmhandler, g_hoff, &g_pfvec, &g_pferr, &g_cr2, &g_pfresume, 0);
    build_tables();
    pm_build_stub(g_stub, g_gdtr, g_idtr, run_suite);

    e9s("[testcpu] begin n="); e9hex(NSTEPS, 2); e9s(" cr3-context-invalidation known-answer\n");
    g_pfvec = 0xFFFFu;
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    for (i = 0; i < NSTEPS; i++) {
        if (g_got[i] == g_want[i]) {
            P++; e9s("[testcpu] "); e9s(g_steps[i].tag); e9s(" pass\n");
        } else {
            F++;
            e9s("[testcpu] "); e9s(g_steps[i].tag); e9s(" FAIL got="); e9hex(g_got[i], 8);
            e9s(" want="); e9hex(g_want[i], 8); e9c('\n');
        }
    }
    if (g_pfvec != 0xFFFFu && g_pfvec != 0u) { e9s("[testcpu] fault vec="); e9hex(g_pfvec, 4); e9c('\n'); }
    e9s("[testcpu] selfcheck P="); e9hex(P, 2); e9s(" F="); e9hex(F, 2); e9c('\n');
    e9s("[testcpu] end\n");
}
