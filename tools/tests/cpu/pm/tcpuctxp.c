/*
 * tools/tests/cpu/pm/tcpuctxp.c — CR3 «맥락» 사이의 무효화, PAE 판 (KNOWN-ANSWER 자기검사 · §ptw-pae)
 *
 * tcpuctx 와 같은 단계를 PAE 표 (PDPT 32 B → PD 8 B × 512 → PT 8 B × 512) 로 다시 밟는다.  JIT 의 §ptw · §shadow-pt 는 PAE 에서
 *   «PDE 단위» 가 2 MB (lin>>21) 이고 맥락 열쇠가 PDPT 주소 (CR3[31:5]) 다 — 그것을 무는 배치:
 *     · 두 맥락의 PDPT 가 «한 프레임» 에 있다 (A = +00h · B = +20h · 남 = +40h) — Linux PAE 의 PDPT 슬랩 꼴.  열쇠를 프레임으로 잡으면
 *       A ↔ B 전환이 서로의 창을 집는다.
 *     · PDPTE 쓰기 (안 도는 맥락 · 지금 맥락 · 같은 프레임의 남) — 실칩은 PDPTE 를 MOV CR3 에서 다시 싣는다.
 *     · 두 맥락이 한 PD 를 같이 쓴다 (커널 PD 꼴) — 그 PT 쓰기가 안 도는 맥락에도 보여야 한다.
 * 정답은 아키텍처다 (tcpuctx 와 같다): MOV CR3 는 PDPTE 를 다시 싣고 비전역 TLB 를 버린다 · INVLPG 는 그 페이지.  HV 레그 (실 CPU) 도
 *   같은 답을 내야 한다.  ★쓰기 «직후·비우기 전» 의 읽기는 안 본다.
 *
 * 배치 (PM16 + PAE 페이징, CPL0, 낮은 2 MB 항등 — PT 하나):
 *   PDPT_A → PD_A → PT_A (L → R0, MA)      PDPT_B → PD_B → PT_B (L → R1/R2)      PT_C (L → R1)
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

/* 페이지 열 + 정렬 여유: 0 PDPT (A +00h · B +20h · 남 +40h) · 1 PD_A · 2 PD_B · 3 PT_A · 4 PT_B · 5 R0 · 6 R1 · 7 R2 · 8 L · 9 PT_C */
#define NPG 10
static unsigned char  g_pages[(NPG + 1) * 4096u];
static unsigned long  g_pg_lin[NPG];
static unsigned short g_pg_off[NPG];
enum { P_PDPT, P_PDA, P_PDB, P_PTA, P_PTB, P_R0, P_R1, P_R2, P_L, P_PTC };
static unsigned short g_l_idx;

static unsigned short g_pfvec, g_pferr, g_pfresume;
static unsigned long  g_cr2;
static unsigned char  g_pmhandler[1024];
static unsigned short g_hoff[32];
static unsigned char  g_pgon[48], g_pgoff[32];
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
    /* §ptw-pae — PDPTE 와 PD 공유 */
    { "pdpte_other" },  /* A 에서 B 의 PDPTE0=PD_A → CR3=B → MA   (안 도는 맥락의 PDPTE 쓰기) */
    { "pdpte_same" },   /* B 에서 자기 PDPTE0=PD_B · 같은 값 CR3 → M1   (실칩은 MOV CR3 에서 PDPTE 를 다시 싣는다) */
    { "pdpt_stranger" },/* B 에서 같은 프레임의 남 PDPT (+40h) 쓰기 → CR3=A → MA */
    { "pdpt_str_b" },   /* → CR3=B → M1 */
    { "shared_pd" },    /* B 도 PD_A 를 쓴다 · B 에서 PT_A 의 PTE[L]=R2 → CR3=A → M2   (공유 PD 의 PT 쓰기가 안 도는 맥락에) */
    { "shared_back" },  /* A 에서 PT_A 의 PTE[L]=R0 → CR3=B → MA */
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
static void set_e64(unsigned char *p, unsigned long lo) { w32(p, lo); w32(p + 4, 0); }
static void set_pte(int pt, int frame) { set_e64(&pg(pt)[(unsigned)g_l_idx * 8], g_pg_lin[frame] | 0x63ul); }
static void set_pde0(int pd, int pt)   { set_e64(&pg(pd)[0], g_pg_lin[pt] | 0x23ul); }
static void set_pdpte0(unsigned off, int pd) { set_e64(&pg(P_PDPT)[off], g_pg_lin[pd] | 0x01ul); }   /* PAE PDPTE: P 만 (1·2 예약) */
/* PAE 켜기 · 끄기 — CR4.PAE 를 PG «전» 에 · PG 를 끈 «뒤» 에 */
static void build_pae_pg(unsigned long pdpt)
{
    int n = 0;
    g_pgon[n++]=0x0F; g_pgon[n++]=0x20; g_pgon[n++]=0xE0;                  /* mov eax,cr4 */
    g_pgon[n++]=0x66; g_pgon[n++]=0x0D; w32(&g_pgon[n], 0x20ul); n+=4;     /* or eax,PAE */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xE0;                  /* mov cr4,eax */
    g_pgon[n++]=0x66; g_pgon[n++]=0xB8; w32(&g_pgon[n], pdpt); n+=4;       /* mov eax,pdpt */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xD8;                  /* mov cr3,eax */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x20; g_pgon[n++]=0xC0;                  /* mov eax,cr0 */
    g_pgon[n++]=0x66; g_pgon[n++]=0x0D; w32(&g_pgon[n], 0x80010000ul); n+=4; /* or eax,PG|WP */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xC0;                  /* mov cr0,eax */
    g_pgon[n++]=0xEB; g_pgon[n++]=0x00;                                    /* jmp short $+2 */
    g_pgon[n++]=0xC3;
    n = 0;
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x20; g_pgoff[n++]=0xC0;               /* mov eax,cr0 */
    g_pgoff[n++]=0x66; g_pgoff[n++]=0x25; w32(&g_pgoff[n], 0x7FFEFFFFul); n+=4; /* and eax,~(PG|WP) */
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x22; g_pgoff[n++]=0xC0;               /* mov cr0,eax */
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x20; g_pgoff[n++]=0xE0;               /* mov eax,cr4 */
    g_pgoff[n++]=0x66; g_pgoff[n++]=0x25; w32(&g_pgoff[n], 0xFFFFFFDFul); n+=4; /* and eax,~PAE */
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x22; g_pgoff[n++]=0xE0;               /* mov cr4,eax */
    g_pgoff[n++]=0xC3;
}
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
    unsigned long pda = g_pg_lin[P_PDPT] + 0x00ul, pdb = g_pg_lin[P_PDPT] + 0x20ul;   /* CR3 = PDPT 주소 — 한 프레임 */
    for (i = 0; i < 512; i++) {
        set_e64(&pg(P_PTA)[i * 8], ((unsigned long)i << 12) | 0x63ul);    /* 항등 2 MB, A+D */
        set_e64(&pg(P_PTB)[i * 8], ((unsigned long)i << 12) | 0x63ul);
        set_e64(&pg(P_PTC)[i * 8], ((unsigned long)i << 12) | 0x63ul);
        set_e64(&pg(P_PDA)[i * 8], 0);
        set_e64(&pg(P_PDB)[i * 8], 0);
        set_e64(&pg(P_PDPT)[i * 8], 0);
    }
    set_pdpte0(0x00, P_PDA);
    set_pdpte0(0x20, P_PDB);
    set_pdpte0(0x40, P_PDA);                                               /* 남의 PDPT */
    set_pde0(P_PDA, P_PTA);
    set_pde0(P_PDB, P_PTB);
    put_marker(P_R0, MA); put_marker(P_R1, M1); put_marker(P_R2, M2);
    set_pte(P_PTA, P_R0);
    set_pte(P_PTB, P_R1);
    set_pte(P_PTC, P_R1);
    build_pae_pg(pda);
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

    /* §ptw-pae — PDPTE (지금 B 는 PD_B → PT_B → R1) · 공유 PD */
    set_cr3(pda); (void)read_l();
    set_pdpte0(0x20, P_PDA); set_cr3(pdb); step(17, MA);                   /* pdpte_other */
    set_pdpte0(0x20, P_PDB); set_cr3(pdb); step(18, M1);                   /* pdpte_same */
    set_pdpte0(0x40, P_PDB); set_cr3(pda); step(19, MA);                   /* pdpt_stranger */
    set_pdpte0(0x40, P_PDA); set_cr3(pdb); step(20, M1);                   /* pdpt_str_b */
    set_pdpte0(0x20, P_PDA); set_cr3(pdb); (void)read_l();                 /* B 도 PD_A */
    set_pte(P_PTA, P_R2); set_cr3(pda); step(21, M2);                      /* shared_pd */
    set_pte(P_PTA, P_R0); set_cr3(pdb); step(22, MA);                      /* shared_back */
    set_pte(P_PTA, P_R1); pge_toggle(); step(23, M1);                      /* pge_flush (B 가 PD_A 를 쓰는 채) */
    set_pdpte0(0x20, P_PDB);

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
    g_l_idx = (unsigned short)((g_pg_lin[P_L] >> 12) & 511u);              /* 낮은 2 MB 안 (COM) */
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

    e9s("[testcpu] begin n="); e9hex(NSTEPS, 2); e9s(" cr3-context-invalidation known-answer (PAE)\n");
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
