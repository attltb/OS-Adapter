/* tools/tests/cpu/pm/psesplit.c
 *
 * §pse-split — 4 MB PSE 페이지 정확성 (DESIGN-P4-CLASS §10 · 2026-11-29: JIT 이 4 MB 페이지를 4 KB 조각으로 TLB 에 담게 됐다).
 * 자기검사형 — 줄마다 PASS/FAIL.  JIT 과 HV 두 엔진에서 같은 줄이 나와야 한다.
 *
 * 뼈대 = pfcost (PM16 · CPL0 · 낮은 4 MB 는 4 KB PT 항등).  CR4.PSE 를 켜고 PDE 둘을 4 MB 페이지로:
 *   PD[1]     선형 0040_0000 → 물리 0040_0000 (항등 4 MB)
 *   PD[0x100] 선형 4000_0000 → 물리 0040_0000 (별칭 4 MB) — 시험마다 다시 쓴다
 * 접근은 FS = 평탄 데이터 (기술자 0x18) + 32 비트 주소 (0x67) · 코드는 기술자 0x20 (base 0040_0000 · 16 비트).
 *   alias      별칭으로 쓰고 항등으로 읽기 — 같은 물리
 *   a_read     PDE 의 A/D 를 지우고 INVLPG → 읽기 → PDE 에 A 만
 *   d_write    A/D 를 지우고 INVLPG → 쓰기 → PDE 에 A·D
 *   invlpg     별칭 PDE 를 물리 0080_0000 으로 · 그 4 MB 안의 «다른» 4 KB 에 INVLPG → 원래 자리 읽기가 새 물리
 *   wp_fault   별칭 PDE RW=0 · CR0.WP=1 · 쓰기 → #PF 오류코드 3 (P|W) · 값 안 바뀜
 *   smc        항등 4 MB 의 코드 (mov ax,imm ; retf) 실행 → 별칭으로 imm 고침 → 다시 실행 = 새 imm
 *
 * Build:  make build/tests/psesplit.com && bash tools/build-testcpu-fixture.sh psesplit
 * Run:    tools/prun.sh once experiments/ini/cpu/psesplit-rm.ini 60 [CPU=HV_ONLY]  → 로그의 [psesplit] 줄
 */
#include "test_lib.h"
#include "pm_entry.h"

#define SEL_CODE16 0x08
#define SEL_DATA16 0x10
#define SEL_FLAT   0x18
#define SEL_HICODE 0x20

static unsigned char  g_gdt[8 * 5];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6], g_idtr[6];
static unsigned long  g_linbase;
static unsigned char  g_pdblock[8192], g_ptblock[8192];
static unsigned long  g_pd_lin, g_pt_lin;
static unsigned char *g_pd, *g_pt;
static unsigned short g_badvec = 0xFFFF, g_dummy_err, g_dummy_res;
static unsigned long  g_dummy_cr2;
static unsigned char  g_pmhandler[1024];
static unsigned short g_hoff[32];
static unsigned char  g_pf_skip[40];
static unsigned short g_pf_err, g_pf_n, g_skip_len;
static unsigned char  g_pgon[40], g_pgoff[16];
static unsigned char  g_code[64];
static unsigned char  g_stub[96];
static unsigned char  g_spin[4] = { 0xEB, 0xFE, 0x90, 0x90 };   /* 기본 처리기의 복귀 자리 — 첫 예외를 남긴다 */
static unsigned long  g_val, g_cr0_wp_on, g_cr0_wp_off;
static unsigned       g_fail;

static void put(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }

/* #PF: 오류코드 기록 · 횟수 · 폴트 명령을 g_skip_len 만큼 건너뛴다 (16 비트 게이트 · [bp+2]=err · [bp+4]=IP) */
static void build_pf_skip(void)
{
    int n = 0;
    put(g_pf_skip, &n, 0x55); put(g_pf_skip, &n, 0x50); put(g_pf_skip, &n, 0x89); put(g_pf_skip, &n, 0xE5);   /* push bp · push ax · mov bp,sp */
    put(g_pf_skip, &n, 0x8B); put(g_pf_skip, &n, 0x46); put(g_pf_skip, &n, 0x04);                            /* mov ax,[bp+4] (err) */
    put(g_pf_skip, &n, 0xA3); w16(&g_pf_skip[n], (unsigned)(void *)&g_pf_err); n += 2;                       /* mov [g_pf_err],ax */
    put(g_pf_skip, &n, 0xFF); put(g_pf_skip, &n, 0x06); w16(&g_pf_skip[n], (unsigned)(void *)&g_pf_n); n += 2;   /* inc word [g_pf_n] */
    put(g_pf_skip, &n, 0xA1); w16(&g_pf_skip[n], (unsigned)(void *)&g_skip_len); n += 2;                     /* mov ax,[g_skip_len] */
    put(g_pf_skip, &n, 0x01); put(g_pf_skip, &n, 0x46); put(g_pf_skip, &n, 0x06);                            /* add [bp+6],ax (IP) */
    put(g_pf_skip, &n, 0x58); put(g_pf_skip, &n, 0x5D);                                                      /* pop ax · pop bp */
    put(g_pf_skip, &n, 0x83); put(g_pf_skip, &n, 0xC4); put(g_pf_skip, &n, 0x02); put(g_pf_skip, &n, 0xCF); /* add sp,2 · iret */
}

/* 한 번 도는 SMC: FS = 평탄 → [body] → ret */
static void run_code(const unsigned char *body, int blen)
{
    int n = 0, i;
    put(g_code, &n, 0xB8); w16(&g_code[n], SEL_FLAT); n += 2;            /* mov ax,0x18 */
    put(g_code, &n, 0x8E); put(g_code, &n, 0xE0);                         /* mov fs,ax */
    for (i = 0; i < blen; i++) put(g_code, &n, body[i]);
    put(g_code, &n, 0xC3);
    ((void (*)(void))(void *)g_code)();
}
/* 선형 lin 의 dword 읽기 → g_val */
static unsigned long rd32(unsigned long lin)
{
    unsigned char b[16]; int n = 0;
    put(b, &n, 0x66); put(b, &n, 0xBB); w32(&b[n], lin); n += 4;                                  /* mov ebx,lin */
    put(b, &n, 0x64); put(b, &n, 0x67); put(b, &n, 0x66); put(b, &n, 0x8B); put(b, &n, 0x03);       /* mov eax,fs:[ebx] */
    put(b, &n, 0x66); put(b, &n, 0xA3); w16(&b[n], (unsigned)(void *)&g_val); n += 2;              /* mov [g_val],eax */
    run_code(b, n);
    return g_val;
}
/* 선형 lin 에 dword 쓰기 (쓰기 명령 길이 = 5 — #PF 건너뛰기용) */
static void wr32(unsigned long lin, unsigned long v)
{
    unsigned char b[20]; int n = 0;
    put(b, &n, 0x66); put(b, &n, 0xBB); w32(&b[n], lin); n += 4;                                  /* mov ebx,lin */
    put(b, &n, 0x66); put(b, &n, 0xB9); w32(&b[n], v); n += 4;                                    /* mov ecx,v */
    put(b, &n, 0x64); put(b, &n, 0x67); put(b, &n, 0x66); put(b, &n, 0x89); put(b, &n, 0x0B);       /* mov fs:[ebx],ecx */
    g_skip_len = 5;
    run_code(b, n);
}
static void invlpg(unsigned long lin)
{
    unsigned char b[12]; int n = 0;
    put(b, &n, 0x66); put(b, &n, 0xBB); w32(&b[n], lin); n += 4;                                  /* mov ebx,lin */
    put(b, &n, 0x64); put(b, &n, 0x67); put(b, &n, 0x0F); put(b, &n, 0x01); put(b, &n, 0x3B);       /* invlpg fs:[ebx] (평탄 — DS 베이스가 안 섞이게) */
    run_code(b, n);
}
/* COM 안의 작은 함수 (mov ax,imm ; ret) — 낮은 4 MB 도 4 MB 항등 페이지라 이 코드가 큰 페이지 조각에서 돈다 */
static unsigned char g_smcfn[8] = { 0xB8, 0x34, 0x12, 0xC3, 0x90, 0x90, 0x90, 0x90 };
static unsigned call_smcfn(void)
{
    unsigned char b[12]; int n = 0;
    put(b, &n, 0xB8); w16(&b[n], (unsigned)(void *)g_smcfn); n += 2;                               /* mov ax,&g_smcfn */
    put(b, &n, 0xFF); put(b, &n, 0xD0);                                                             /* call ax */
    put(b, &n, 0xA3); w16(&b[n], (unsigned)(void *)&g_val); n += 2;                                /* mov [g_val],ax */
    g_val = 0;
    run_code(b, n);
    return (unsigned)(g_val & 0xFFFFul);
}
static void set_cr0_wp(int on)
{
    unsigned char b[16]; int n = 0;
    put(b, &n, 0x0F); put(b, &n, 0x20); put(b, &n, 0xC0);                                         /* mov eax,cr0 */
    if (on) { put(b, &n, 0x66); put(b, &n, 0x0D); w32(&b[n], 0x00010000ul); n += 4; }             /* or eax,WP */
    else    { put(b, &n, 0x66); put(b, &n, 0x25); w32(&b[n], 0xFFFEFFFFul); n += 4; }             /* and eax,~WP */
    put(b, &n, 0x0F); put(b, &n, 0x22); put(b, &n, 0xC0);                                         /* mov cr0,eax */
    run_code(b, n);
}
static void set_cr4_pse(int on)
{
    unsigned char b[16]; int n = 0;
    put(b, &n, 0x0F); put(b, &n, 0x20); put(b, &n, 0xE0);                                         /* mov eax,cr4 */
    if (on) { put(b, &n, 0x66); put(b, &n, 0x83); put(b, &n, 0xC8); put(b, &n, 0x10); }          /* or eax,PSE */
    else    { put(b, &n, 0x66); put(b, &n, 0x83); put(b, &n, 0xE0); put(b, &n, 0xEF); }          /* and eax,~PSE */
    put(b, &n, 0x0F); put(b, &n, 0x22); put(b, &n, 0xE0);                                         /* mov cr4,eax */
    run_code(b, n);
}
static unsigned long pde(unsigned i)          { return (unsigned long)g_pd[i * 4] | ((unsigned long)g_pd[i * 4 + 1] << 8) | ((unsigned long)g_pd[i * 4 + 2] << 16) | ((unsigned long)g_pd[i * 4 + 3] << 24); }
static void set_pde(unsigned i, unsigned long v) { w32(&g_pd[i * 4], v); }

static void check(const char *name, unsigned long got, unsigned long want)
{
    log_str("[psesplit] "); log_str(name); log_str(" got="); log_hex32(got); log_str(" want="); log_hex32(want);
    log_str(got == want ? " PASS" : " FAIL"); log_nl();
    if (got != want) g_fail++;
}

#define ALIAS  0x40000000ul
#define ALIAS2 0x40400000ul   /* PD[0x101] → 물리 0 (낮은 4 MB — COM 이 사는 곳) */
#define HI    0x00400000ul
static void suite(void)
{
    unsigned long v;
    /* alias — 별칭으로 쓰고 항등으로 읽기 */
    wr32(ALIAS + 0x1234ul, 0xA5A51111ul);
    check("alias", rd32(HI + 0x1234ul), 0xA5A51111ul);
    /* a_read — A/D 지우고 읽기: PDE 에 A 만 */
    set_pde(0x100, HI | 0x83ul); invlpg(ALIAS + 0x1234ul);
    (void)rd32(ALIAS + 0x1234ul);
    check("a_read", pde(0x100) & 0x60ul, 0x20ul);
    /* d_write — 쓰기: A·D */
    set_pde(0x100, HI | 0x83ul); invlpg(ALIAS + 0x1234ul);
    wr32(ALIAS + 0x2000ul, 0x22223333ul);
    check("d_write", pde(0x100) & 0x60ul, 0x60ul);
    /* invlpg — 같은 4 MB 의 다른 4 KB 에 INVLPG 해도 사상 전체가 바뀐다 */
    set_pde(0x100, (HI + 0x400000ul) | 0x83ul); invlpg(ALIAS);      /* 별칭을 잠깐 물리 0080_0000 으로 — 거기 표지를 적는다 */
    wr32(ALIAS + 0x1234ul, 0x77778888ul);
    set_pde(0x100, HI | 0x83ul); invlpg(ALIAS);
    check("invlpg_old", rd32(ALIAS + 0x1234ul), 0xA5A51111ul);       /* 옛 사상을 TLB 에 */
    set_pde(0x100, (HI + 0x400000ul) | 0x83ul);
    invlpg(ALIAS + 0x3FF000ul);                                      /* 다른 조각 */
    check("invlpg", rd32(ALIAS + 0x1234ul), 0x77778888ul);
    set_pde(0x100, HI | 0x83ul); invlpg(ALIAS);
    /* wp_fault — RW=0 · WP=1 · CPL0 쓰기 → #PF(3) · 값 그대로 */
    wr32(ALIAS + 0x3000ul, 0x12340000ul);
    set_pde(0x100, HI | 0x81ul); invlpg(ALIAS + 0x3000ul);
    set_cr0_wp(1);
    g_pf_n = 0; g_pf_err = 0xFFFF;
    wr32(ALIAS + 0x3000ul, 0xDEADBEEFul);
    set_cr0_wp(0);
    check("wp_fault_n", g_pf_n, 1ul);
    check("wp_fault_err", g_pf_err, 3ul);
    set_pde(0x100, HI | 0x83ul); invlpg(ALIAS + 0x3000ul);
    check("wp_value", rd32(ALIAS + 0x3000ul), 0x12340000ul);
    /* smc — 항등 4 MB 위의 코드 실행 → 다른 선형 별칭 (ALIAS2 → 물리 0) 으로 고침 → 다시 */
    {   unsigned long fl = ALIAS2 + g_linbase + (unsigned)(void *)g_smcfn;
        check("smc_first", call_smcfn(), 0x1234ul);
        v = call_smcfn(); (void)v;                                   /* 번역 굳히기 */
        (void)rd32(fl);                                               /* 별칭 조각을 TLB 에 (코드 번역 «뒤» 에 채운 조각) */
        wr32(fl, 0xC35678B8ul);                                      /* mov ax,5678h ; ret — 별칭 조각으로 코드 프레임에 쓴다 */
        check("smc_second", call_smcfn(), 0x5678ul);
        wr32(fl, 0xC39ABCB8ul);                                      /* 한 번 더 — 이미 채워진 조각으로 */
        check("smc_third", call_smcfn(), 0x9ABCul); }
}

extern void run_suite(void);
void run_suite(void)
{
    int i;
    g_pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void *)g_pdblock);
    g_pt = g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void *)g_ptblock);
    for (i = 0; i < 1024; i++) w32(&g_pt[i * 4], ((unsigned long)i << 12) | 0x63);
    for (i = 0; i < 1024; i++) w32(&g_pd[i * 4], 0);
    w32(&g_pd[0], 0xE3ul);                                           /* 낮은 4 MB 도 4 MB 항등 (A·D 미리) — COM 이 큰 페이지 조각에서 돈다 */
    set_pde(0x101, 0x83ul);                                          /* 별칭2 → 물리 0 */
    set_pde(1, HI | 0xE3ul);                                         /* 항등 4 MB (A·D 미리) */
    set_pde(0x100, HI | 0x83ul);                                     /* 별칭 4 MB */
    build_pf_skip();
    set_gate(&g_idt[14 * 8], (unsigned short)(unsigned)(void *)g_pf_skip, SEL_CODE16, 0x86);
    set_cr4_pse(1);
    pm_build_pg(g_pgon, g_pgoff, g_pd_lin);
    ((void (*)(void))(void *)g_pgon)();
    set_cr0_wp(0);
    suite();
    ((void (*)(void))(void *)g_pgoff)();
    set_cr4_pse(0);
}

void main(void)
{
    int i;
    irq_off();
    g_dummy_res = (unsigned short)(unsigned)(void *)g_spin;
    pm_build_handlers(g_pmhandler, g_hoff, &g_badvec, &g_dummy_err, &g_dummy_cr2, &g_dummy_res, 0);
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul, 0x92, 0x00);
    set_desc(&g_gdt[SEL_FLAT],   0ul,       0xFFFFFul, 0x92, 0x80);  /* 평탄 데이터 · G=1 (4 GB) · 16 비트 */
    set_desc(&g_gdt[SEL_HICODE], HI,        0xFFFFul, 0x9A, 0x00);   /* 항등 4 MB 의 코드 */
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_hoff[i], SEL_CODE16, 0x86);
    g_pd_lin = (g_linbase + (unsigned)(void *)g_pdblock + 0xFFFul) & ~0xFFFul;
    g_pt_lin = (g_linbase + (unsigned)(void *)g_ptblock + 0xFFFul) & ~0xFFFul;
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    pm_build_stub(g_stub, g_gdtr, g_idtr, run_suite);
    testcpu_arm();
    log_str("[psesplit] begin badvec@"); log_hex32(g_linbase + (unsigned)(void *)&g_badvec);
    log_str(" err@"); log_hex32(g_linbase + (unsigned)(void *)&g_dummy_err);
    log_str(" cr2@"); log_hex32(g_linbase + (unsigned)(void *)&g_dummy_cr2); log_nl();
    ((void (*)(void))(void *)g_stub)();
    log_str("[psesplit] badvec="); log_hex16(g_badvec); log_str(" fails="); log_dec(g_fail); log_nl();
    log_str("[psesplit] end"); log_nl();
    halt_guest();
}
