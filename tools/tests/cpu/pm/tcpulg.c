/*
 * tools/tests/cpu/pm/tcpulg.c — 큰 페이지 (PSE 4 MB · PAE 2 MB) 의 무효화 (KNOWN-ANSWER 자기검사 · §win-large)
 *
 * JIT 은 큰 페이지의 4 KB 조각도 창 (링 0 VM 의 게스트 선형 창) 에 붙인다 (§win-large · DESIGN-SHADOW-PT §11).  조각에는 PTE 가 없어
 *   무효화가 PDE 와 INVLPG 에 걸린다 — 그 갈래를 문다:
 *     · INVLPG 그 주소 · 같은 큰 페이지의 «다른» 주소 (SDM: 그 주소를 담은 페이지 — 큰 페이지 통째)
 *     · 같은 값 MOV CR3 (지금 맥락의 PDE 대기) · 안 도는 맥락의 PDE 쓰기 · 떠날 때 치르는 대기
 *     · 큰 페이지에 쓰기 (D 는 PDE) 뒤 사상 바꾸기 · 큰 페이지 ↔ PT 바꾸기 (CR3 · INVLPG)
 *   같은 단계를 2 단 (CR4.PSE · 4 MB) 과 PAE (2 MB · 두 맥락의 PDPT 가 한 프레임) 로 두 번 밟는다.
 * 정답은 아키텍처다: MOV CR3 는 비전역 TLB 를 다 버리고 · INVLPG 는 그 주소를 담은 페이지 (큰 페이지면 통째).  HV 레그 (실 CPU) 도 같은
 *   답을 내야 한다.  ★쓰기 «직후·비우기 전» 의 읽기는 안 본다.
 *
 * 배치 (PM16 + 페이징, CPL0): 선형 0 = 항등 큰 페이지 (COM · 표) · 선형 L = 8 MB + 5000h 는 큰 페이지 R0/R1/R2 (물리 16 · 20 · 24 MB) 또는
 *   PT (L 칸 → R2) 를 가리킨다.  L 접근은 FS = 평평한 4 GB (선택자 18h) 로.
 * 출력: 단계마다 `[testcpu] <p|a>.<tag> pass|FAIL got= want=` · `[testcpu] selfcheck P=.. F=..` · `[testcpu] end`.
 */
#include "testcpu_common.h"
#include "pm_entry.h"

#define SEL_CODE16 0x08
#define SEL_DATA16 0x10
#define SEL_FLAT   0x18
static unsigned char  g_gdt[8 * 4];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;

/* 페이지 넷 + 정렬 여유: 0 PDPT (PAE · A +00h · B +20h) · 1 PD_A · 2 PD_B · 3 PT */
#define NPG 4
static unsigned char  g_pages[(NPG + 1) * 4096u];
static unsigned long  g_pg_lin[NPG];
static unsigned short g_pg_off[NPG];
enum { P_PDPT, P_PDA, P_PDB, P_PT };

static unsigned short g_pfvec, g_pferr, g_pfresume;
static unsigned long  g_cr2;
static unsigned char  g_pmhandler[1024];
static unsigned short g_hoff[32];
static unsigned char  g_pgon[48], g_pgoff[32];
static unsigned char  g_stub[96];
static unsigned char  g_code[48];
static unsigned long  g_res;

#define LIN   0x00805000ul
#define R0    0x01000000ul
#define R1    0x01400000ul
#define R2    0x01800000ul
#define MA 0xA0A0A0A1ul
#define M1 0xB1B1B1B2ul
#define M2 0xC2C2C2C3ul
#define M3 0xD3D3D3D4ul

static const char *const g_tags[] = {
    "base",         /* PDE_L=R0 · CR3 → MA */
    "invlpg",       /* PDE_L=R1 · INVLPG [L] → M1 */
    "invlpg_sib",   /* PDE_L=R2 · INVLPG [L+1000h] (같은 큰 페이지) → M2 */
    "reload",       /* PDE_L=R0 · 같은 값 CR3 → MA */
    "b_first",      /* CR3=B (PDE_L=R1) → M1 */
    "other_pde",    /* A 에서 B 의 PDE_L=R2 → CR3=B → M2 */
    "pend_leave",   /* B 에서 자기 PDE_L=R0 → CR3=A → CR3=B → MA */
    "dirty",        /* A 에서 [L]=M3 (R0) · PDE_L=R1 · CR3 → M1 */
    "dirty_back",   /* PDE_L=R0 · CR3 → M3 */
    "to_pt",        /* PDE_L=PT (L → R2) · CR3 → M2 */
    "pt_back",      /* PDE_L=R1 · CR3 → M1 */
    "to_pt_invlpg", /* PDE_L=PT · INVLPG [L] → M2 */
    "back_invlpg",  /* PDE_L=R0 · INVLPG [L] → MA */
    "pge_flush",    /* PDE_L=R1 · CR4.PGE 껐다 켬 (전역 비우기) → M1   (§pge-reload) */
};
#define NSTEPS (int)(sizeof(g_tags) / sizeof(g_tags[0]))
static unsigned long  g_got[2][NSTEPS], g_want[2][NSTEPS];
static int            g_pae;                  /* 지금 모드: 0 = 2 단 PSE · 1 = PAE */

static void run_code(int n) { g_code[n] = 0xC3; ((void (*)(void))(void *)g_code)(); }
static int  fs_flat(int n) { g_code[n++] = 0xB8; w16(&g_code[n], SEL_FLAT); n += 2; g_code[n++] = 0x8E; g_code[n++] = 0xE0; return n; }      /* mov ax,18h · mov fs,ax */
static int  fs_back(int n) { g_code[n++] = 0xB8; w16(&g_code[n], SEL_DATA16); n += 2; g_code[n++] = 0x8E; g_code[n++] = 0xE0; return n; }
static int  ebx_imm(int n, unsigned long v) { g_code[n++] = 0x66; g_code[n++] = 0xBB; w32(&g_code[n], v); return n + 4; }                       /* mov ebx,v */
static void set_cr3(unsigned long v)
{
    int n = 0;
    g_code[n++] = 0x66; g_code[n++] = 0xB8; w32(&g_code[n], v); n += 4;    /* mov eax,v */
    g_code[n++] = 0x0F; g_code[n++] = 0x22; g_code[n++] = 0xD8;            /* mov cr3,eax */
    run_code(n);
}
static unsigned long read_l(void)
{
    int n = fs_flat(0);
    g_res = 0;
    n = ebx_imm(n, LIN);
    g_code[n++] = 0x64; g_code[n++] = 0x67; g_code[n++] = 0x66; g_code[n++] = 0x8B; g_code[n++] = 0x03;   /* mov eax,fs:[ebx] */
    g_code[n++] = 0x66; g_code[n++] = 0xA3; w16(&g_code[n], (unsigned)(void *)&g_res); n += 2;          /* mov [g_res],eax */
    run_code(fs_back(n));
    return g_res;
}
static void write_l(unsigned long v)
{
    int n = fs_flat(0);
    n = ebx_imm(n, LIN);
    g_code[n++] = 0x66; g_code[n++] = 0xB8; w32(&g_code[n], v); n += 4;    /* mov eax,v */
    g_code[n++] = 0x64; g_code[n++] = 0x67; g_code[n++] = 0x66; g_code[n++] = 0x89; g_code[n++] = 0x03;   /* mov fs:[ebx],eax */
    run_code(fs_back(n));
}
static void invlpg_at(unsigned long lin)
{
    int n = fs_flat(0);
    n = ebx_imm(n, lin);
    g_code[n++] = 0x64; g_code[n++] = 0x67; g_code[n++] = 0x0F; g_code[n++] = 0x01; g_code[n++] = 0x3B;   /* invlpg fs:[ebx] */
    run_code(fs_back(n));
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
static void set_ent(int page, unsigned idx, unsigned long lo)
{
    if (g_pae) { w32(&pg(page)[idx * 8u], lo); w32(&pg(page)[idx * 8u + 4u], 0); }
    else         w32(&pg(page)[idx * 4u], lo);
}
static unsigned pdi_l(void) { return g_pae ? (unsigned)(LIN >> 21) : (unsigned)(LIN >> 22); }
static void pde_large(int pd, unsigned long r) { set_ent(pd, pdi_l(), r | 0xE3ul); }                 /* P RW A D PS */
static void pde_pt(int pd)                    { set_ent(pd, pdi_l(), g_pg_lin[P_PT] | 0x23ul); }
static unsigned long cr3_of(int pd)
{
    if (!g_pae) return g_pg_lin[pd];
    return g_pg_lin[P_PDPT] + (pd == P_PDA ? 0x00ul : 0x20ul);
}
static void step(int i, unsigned long want)
{
    unsigned long a = read_l(), b = read_l();
    g_got[g_pae][i] = (a == b) ? a : (a ^ 0x80000000ul);
    g_want[g_pae][i] = want;
}
static void build_pg(unsigned long cr4bit, unsigned long cr3)
{
    int n = 0;
    g_pgon[n++]=0x0F; g_pgon[n++]=0x20; g_pgon[n++]=0xE0;                  /* mov eax,cr4 */
    g_pgon[n++]=0x66; g_pgon[n++]=0x0D; w32(&g_pgon[n], cr4bit); n+=4;     /* or eax,PSE|PAE */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xE0;                  /* mov cr4,eax */
    g_pgon[n++]=0x66; g_pgon[n++]=0xB8; w32(&g_pgon[n], cr3); n+=4;        /* mov eax,cr3v */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xD8;                  /* mov cr3,eax */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x20; g_pgon[n++]=0xC0;                  /* mov eax,cr0 */
    g_pgon[n++]=0x66; g_pgon[n++]=0x0D; w32(&g_pgon[n], 0x80010000ul); n+=4; /* or eax,PG|WP */
    g_pgon[n++]=0x0F; g_pgon[n++]=0x22; g_pgon[n++]=0xC0;                  /* mov cr0,eax */
    g_pgon[n++]=0xEB; g_pgon[n++]=0x00;
    g_pgon[n++]=0xC3;
    n = 0;
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x20; g_pgoff[n++]=0xC0;
    g_pgoff[n++]=0x66; g_pgoff[n++]=0x25; w32(&g_pgoff[n], 0x7FFEFFFFul); n+=4; /* and eax,~(PG|WP) */
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x22; g_pgoff[n++]=0xC0;
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x20; g_pgoff[n++]=0xE0;               /* mov eax,cr4 */
    g_pgoff[n++]=0x66; g_pgoff[n++]=0x25; w32(&g_pgoff[n], ~cr4bit); n+=4; /* and eax,~bit */
    g_pgoff[n++]=0x0F; g_pgoff[n++]=0x22; g_pgoff[n++]=0xE0;
    g_pgoff[n++]=0xC3;
}

static void one_mode(int pae)
{
    unsigned i, nent;
    unsigned long a, b;
    g_pae = pae;
    nent = pae ? 512u : 1024u;
    for (i = 0; i < nent; i++) { set_ent(P_PDA, i, 0); set_ent(P_PDB, i, 0); set_ent(P_PT, i, 0); }
    for (i = 0; i < 4096u; i++) pg(P_PDPT)[i] = 0;
    if (pae) {
        w32(&pg(P_PDPT)[0x00], g_pg_lin[P_PDA] | 1ul); w32(&pg(P_PDPT)[0x20], g_pg_lin[P_PDB] | 1ul);
    }
    set_ent(P_PDA, 0, 0xE3ul); set_ent(P_PDB, 0, 0xE3ul);                 /* 선형 0 = 항등 큰 페이지 (COM · 표) */
    set_ent(P_PT, (unsigned)((LIN >> 12) & (nent - 1u)), (R2 + ((LIN >> 12) & (nent - 1u)) * 4096ul) | 0x63ul);   /* L 칸 → R2 의 같은 칸 */
    a = cr3_of(P_PDA); b = cr3_of(P_PDB);
    pde_large(P_PDA, R0); pde_large(P_PDB, R1);
    build_pg(pae ? 0x20ul : 0x10ul, a);
    ((void (*)(void))(void *)g_pgon)();
    /* 마커 — R0/R1/R2 의 L 자리 (CR3 로 매번 비운다) */
    pde_large(P_PDA, R1); set_cr3(a); write_l(M1);
    pde_large(P_PDA, R2); set_cr3(a); write_l(M2);
    pde_large(P_PDA, R0); set_cr3(a); write_l(MA);

    step(0, MA);                                                           /* base */
    pde_large(P_PDA, R1); invlpg_at(LIN); step(1, M1);                      /* invlpg */
    pde_large(P_PDA, R2); invlpg_at(LIN + 0x1000ul); step(2, M2);          /* invlpg_sib */
    pde_large(P_PDA, R0); set_cr3(a); step(3, MA);                          /* reload */
    set_cr3(b); step(4, M1);                                               /* b_first */
    set_cr3(a); (void)read_l(); pde_large(P_PDB, R2); set_cr3(b); step(5, M2);   /* other_pde */
    pde_large(P_PDB, R0); set_cr3(a); (void)read_l(); set_cr3(b); step(6, MA);   /* pend_leave */
    set_cr3(a); write_l(M3); pde_large(P_PDA, R1); set_cr3(a); step(7, M1);      /* dirty */
    pde_large(P_PDA, R0); set_cr3(a); step(8, M3);                          /* dirty_back */
    write_l(MA);
    pde_pt(P_PDA); set_cr3(a); step(9, M2);                                 /* to_pt */
    pde_large(P_PDA, R1); set_cr3(a); step(10, M1);                         /* pt_back */
    pde_pt(P_PDA); invlpg_at(LIN); step(11, M2);                            /* to_pt_invlpg */
    pde_large(P_PDA, R0); invlpg_at(LIN); step(12, MA);                     /* back_invlpg */
    pde_large(P_PDA, R1); pge_toggle(); step(13, M1);                       /* pge_flush */

    ((void (*)(void))(void *)g_pgoff)();
}
void run_suite(void) { one_mode(0); one_mode(1); }

static void build_tables(void)
{
    int i;
    unsigned long base;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul, 0x92, 0x00);
    set_desc(&g_gdt[SEL_FLAT], 0ul, 0xFFFFFul, 0x92, 0x80);                /* 평평한 4 GB (G) */
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_hoff[i], SEL_CODE16, 0x86);
    base = (g_linbase + (unsigned)(void *)g_pages + 0xFFFul) & ~0xFFFul;
    for (i = 0; i < NPG; i++) {
        g_pg_lin[i] = base + (unsigned long)i * 4096ul;
        g_pg_off[i] = (unsigned short)(g_pg_lin[i] - g_linbase);
    }
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}

void main(void)
{
    int m, i, P = 0, F = 0;
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    (void)in_word(DBG_IODEBUG);

    pm_build_handlers(g_pmhandler, g_hoff, &g_pfvec, &g_pferr, &g_cr2, &g_pfresume, 0);
    build_tables();
    pm_build_stub(g_stub, g_gdtr, g_idtr, run_suite);

    e9s("[testcpu] begin n="); e9hex(2 * NSTEPS, 2); e9s(" large-page invalidation known-answer (PSE · PAE)\n");
    g_pfvec = 0xFFFFu;
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    for (m = 0; m < 2; m++)
        for (i = 0; i < NSTEPS; i++) {
            e9s("[testcpu] "); e9s(m ? "a." : "p."); e9s(g_tags[i]);
            if (g_got[m][i] == g_want[m][i]) { P++; e9s(" pass\n"); }
            else { F++; e9s(" FAIL got="); e9hex(g_got[m][i], 8); e9s(" want="); e9hex(g_want[m][i], 8); e9c('\n'); }
        }
    if (g_pfvec != 0xFFFFu && g_pfvec != 0u) { e9s("[testcpu] fault vec="); e9hex(g_pfvec, 4); e9s(" cr2="); e9hex(g_cr2, 8); e9c('\n'); }
    e9s("[testcpu] selfcheck P="); e9hex(P, 2); e9s(" F="); e9hex(F, 2); e9c('\n');
    e9s("[testcpu] end\n");
}
