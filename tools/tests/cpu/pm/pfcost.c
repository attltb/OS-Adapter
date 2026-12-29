/* tools/tests/cpu/pm/pfcost.c
 *
 * §pf-cost — 페이지 폴트 한 번 · 그 부품의 «호스트» 비용을 잰다 (DESIGN-P4-CLASS §10 A-OS · 2026-11-29:
 *   Linux 부팅의 페이지 폴트가 몰리는 구간이 JIT 에서 9-13 MHz 로 기었다 — C 메모리 길 · PT 감시 쓰기 · TLB 재계산).
 *
 * ★측정 도구다 — 판정 클래스가 아니다 (캠페인 목록에 없다).  읽는 것은 로그의 `[host-mark] <ns>` 줄 (§host-mark ·
 *   `out 0xE9, 1`) — 게스트 RDTSC 는 페이서 시간이라 호스트 비용을 못 잰다.
 *
 * 뼈대 = tcpupf (PM16 · CPL0 · 자체 페이징 — 낮은 4 MB 항등 · A+D 미리 · 시험 페이지 하나).  각 꼴은 보호 모드 «안» 에서
 *   ITERS 바퀴 도는 SMC 고리 하나 — 앞뒤에 표식.  두 번 돈다 (첫 판 = 번역 포함 · 둘째 판을 읽는다).
 *   base     mov ax,[bx]                                              기준 (고리 + 읽기)
 *   ptw      mov [pte],eax (같은 값) · mov ax,[bx]                     감시되는 페이지 표 쓰기
 *   invlpg   invlpg [bx] · mov ax,[bx]                                 TLB 무효화
 *   ptwinv   mov [pte],eax · invlpg [bx] · mov ax,[bx]                 위 둘
 *   fault    mov dword [pte],0 · invlpg [bx] · mov ax,[bx] → #PF → 처리기가 PTE 를 채우고 iret (읽기가 다시 돈다)
 *   fskip    (PTE 비운 채) mov ax,[bx] → #PF → 처리기가 IP 만 2 넘기고 iret          폴트 배달 + IRET 만
 *   dirty    mov dword [pte],P|RW|A (D 없음) · invlpg [bx] · mov [bx],ax                A/D (D 세우기) 갱신
 *
 * Build:  make build/tests/pfcost.com && bash tools/build-testcpu-fixture.sh pfcost
 * Run:    tools/prun.sh once experiments/ini/cpu/pfcost-rm.ini 90 [CPU=HV_ONLY]  → 로그의 [pfcost] · [host-mark] 줄
 */
#include "test_lib.h"
#include "pm_entry.h"

#define ITERS 5000u
#ifndef PFCOST_PASSES
#define PFCOST_PASSES 2   /* 프로파일 판은 크게 (perf 가 볼 만큼) — 아래 표식 해석은 pass 0·1 만 */
#endif
#define SEL_CODE16 0x08
#define SEL_DATA16 0x10

static unsigned char  g_gdt[8 * 4];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6], g_idtr[6];
static unsigned long  g_linbase;
static unsigned char  g_pdblock[8192], g_ptblock[8192], g_testblock[8192];
static unsigned long  g_pd_lin, g_pt_lin, g_test_lin;
static unsigned short g_test_off, g_test_idx;
static unsigned char *g_pt;
static unsigned short g_pte_off;              /* DS 오프셋 — 시험 페이지의 PTE */
static unsigned long  g_pte_val;              /* 시험 페이지 PTE (P|RW|A|D) */

/* #PF 를 뺀 벡터 — 들어오면 기록만 하고 멈춘다 (측정이 틀렸다는 뜻) */
static unsigned short g_badvec = 0xFFFF;
static unsigned short g_dummy_err, g_dummy_res;
static unsigned long  g_dummy_cr2;
static unsigned char  g_pmhandler[1024];
static unsigned short g_hoff[32];
static unsigned char  g_pf_fix[32], g_pf_skip[16];
static unsigned char  g_pgon[40], g_pgoff[16];
static unsigned char  g_code[96];
static unsigned char  g_stub[96];

static void put(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }

/* #PF 처리기 둘 (16 비트 게이트 · CPL0 → CPL0: [sp] = err · [sp+2] = IP) */
static void build_pf_handlers(void)
{
    int n = 0;
    /* fix: PTE 를 다시 채우고 같은 명령으로 돌아간다 */
    put(g_pf_fix, &n, 0x66); put(g_pf_fix, &n, 0x50);                              /* push eax */
    put(g_pf_fix, &n, 0x66); put(g_pf_fix, &n, 0xA1); w16(&g_pf_fix[n], (unsigned)(void *)&g_pte_val); n += 2;   /* mov eax,[pte_val] */
    put(g_pf_fix, &n, 0x66); put(g_pf_fix, &n, 0xA3); w16(&g_pf_fix[n], g_pte_off); n += 2;                       /* mov [pte],eax */
    put(g_pf_fix, &n, 0x66); put(g_pf_fix, &n, 0x58);                              /* pop eax */
    put(g_pf_fix, &n, 0x83); put(g_pf_fix, &n, 0xC4); put(g_pf_fix, &n, 0x02);     /* add sp,2 (err) */
    put(g_pf_fix, &n, 0xCF);                                                        /* iret */
    n = 0;
    /* skip: 읽기 (8B 07 = 2 바이트) 를 건너뛴다 */
    put(g_pf_skip, &n, 0x55); put(g_pf_skip, &n, 0x89); put(g_pf_skip, &n, 0xE5);  /* push bp; mov bp,sp */
    put(g_pf_skip, &n, 0x83); put(g_pf_skip, &n, 0x46); put(g_pf_skip, &n, 0x04); put(g_pf_skip, &n, 0x02);   /* add word [bp+4],2 */
    put(g_pf_skip, &n, 0x5D);                                                       /* pop bp */
    put(g_pf_skip, &n, 0x83); put(g_pf_skip, &n, 0xC4); put(g_pf_skip, &n, 0x02);  /* add sp,2 */
    put(g_pf_skip, &n, 0xCF);                                                       /* iret */
}
static void set_pf_gate(const unsigned char *h) { set_gate(&g_idt[14 * 8], (unsigned short)(unsigned)(void *)h, SEL_CODE16, 0x86); }

/* 고리: mov bx,test_off · mov eax,pte_val · invlpg [bx] · mov cx,ITERS · mark · L: body · dec cx · jnz L · mark · ret */
static void run_case(const char *name, const unsigned char *body, int blen, unsigned pass)
{
    int n = 0, top, i;
    put(g_code, &n, 0xBB); w16(&g_code[n], g_test_off); n += 2;                      /* mov bx,test_off */
    put(g_code, &n, 0x66); put(g_code, &n, 0xA1); w16(&g_code[n], (unsigned)(void *)&g_pte_val); n += 2;   /* mov eax,[pte_val] */
    put(g_code, &n, 0x0F); put(g_code, &n, 0x01); put(g_code, &n, 0x3F);             /* invlpg [bx] — 꼴 사이의 낡은 사상을 비운다 (표식 밖) */
    put(g_code, &n, 0xB9); w16(&g_code[n], ITERS); n += 2;                           /* mov cx,ITERS */
    put(g_code, &n, 0x50); put(g_code, &n, 0xB0); put(g_code, &n, 0x01); put(g_code, &n, 0xE6); put(g_code, &n, 0xE9); put(g_code, &n, 0x58);   /* push ax · mov al,1 · out e9 · pop ax */
    top = n;
    for (i = 0; i < blen; i++) put(g_code, &n, body[i]);
    put(g_code, &n, 0x49);                                                            /* dec cx */
    put(g_code, &n, 0x0F); put(g_code, &n, 0x85); w16(&g_code[n], (unsigned)(top - (n + 2))); n += 2;   /* jnz L (rel16) */
    put(g_code, &n, 0xB0); put(g_code, &n, 0x01); put(g_code, &n, 0xE6); put(g_code, &n, 0xE9);         /* mov al,1 · out e9 */
    put(g_code, &n, 0xC3);
    log_str("[pfcost] "); log_str(name); log_str(" pass="); log_dec(pass); log_nl();
    ((void (*)(void))(void *)g_code)();
}

static void set_pte(unsigned long v) { w32(&g_pt[(unsigned)g_test_idx * 4], v); }

static void run_suite_body(void)
{
    unsigned char b_base[2]   = { 0x8B, 0x07 };                                       /* mov ax,[bx] */
    unsigned char b_ptw[6], b_inv[5], b_ptwinv[9], b_fault[14], b_dirty[14];
    unsigned pass;
    int n;
    n = 0; put(b_ptw, &n, 0x66); put(b_ptw, &n, 0xA3); w16(&b_ptw[n], g_pte_off); n += 2; put(b_ptw, &n, 0x8B); put(b_ptw, &n, 0x07);
    n = 0; put(b_inv, &n, 0x0F); put(b_inv, &n, 0x01); put(b_inv, &n, 0x3F); put(b_inv, &n, 0x8B); put(b_inv, &n, 0x07);
    n = 0; put(b_ptwinv, &n, 0x66); put(b_ptwinv, &n, 0xA3); w16(&b_ptwinv[n], g_pte_off); n += 2;
           put(b_ptwinv, &n, 0x0F); put(b_ptwinv, &n, 0x01); put(b_ptwinv, &n, 0x3F); put(b_ptwinv, &n, 0x8B); put(b_ptwinv, &n, 0x07);
    n = 0; put(b_fault, &n, 0x66); put(b_fault, &n, 0xC7); put(b_fault, &n, 0x06); w16(&b_fault[n], g_pte_off); n += 2; w32(&b_fault[n], 0ul); n += 4;   /* mov dword [pte],0 */
           put(b_fault, &n, 0x0F); put(b_fault, &n, 0x01); put(b_fault, &n, 0x3F); put(b_fault, &n, 0x8B); put(b_fault, &n, 0x07);
    n = 0; put(b_dirty, &n, 0x66); put(b_dirty, &n, 0xC7); put(b_dirty, &n, 0x06); w16(&b_dirty[n], g_pte_off); n += 2;
           w32(&b_dirty[n], (g_test_lin & ~0xFFFul) | 0x23ul); n += 4;                                                         /* P|RW|A (D 없음) */
           put(b_dirty, &n, 0x0F); put(b_dirty, &n, 0x01); put(b_dirty, &n, 0x3F); put(b_dirty, &n, 0x89); put(b_dirty, &n, 0x07);   /* mov [bx],ax */

    for (pass = 0; pass < PFCOST_PASSES; pass++) {
        set_pte(g_pte_val); set_pf_gate(g_pf_fix);
        run_case("base",   b_base,   2,  pass);
        run_case("ptw",    b_ptw,    6,  pass);
        run_case("invlpg", b_inv,    5,  pass);
        run_case("ptwinv", b_ptwinv, 9,  pass);
        run_case("fault",  b_fault,  14, pass);
        run_case("dirty",  b_dirty,  14, pass);
        set_pf_gate(g_pf_skip); set_pte(0ul);
        run_case("fskip",  b_base,   2,  pass);
        set_pte(g_pte_val); set_pf_gate(g_pf_fix);
    }
}

extern void run_suite(void);
void run_suite(void)
{
    int i;
    unsigned char *pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void *)g_pdblock);
    g_pt = g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void *)g_ptblock);
    g_pte_off = (unsigned short)((unsigned)(void *)g_pt + (unsigned)g_test_idx * 4u);
    g_pte_val = (g_test_lin & ~0xFFFul) | 0x63ul;
    for (i = 0; i < 1024; i++) w32(&g_pt[i * 4], ((unsigned long)i << 12) | 0x63);
    for (i = 0; i < 1024; i++) w32(&pd[i * 4], 0);
    w32(&pd[0], g_pt_lin | 0x23);
    build_pf_handlers();
    pm_build_pg(g_pgon, g_pgoff, g_pd_lin);
    ((void (*)(void))(void *)g_pgon)();
    run_suite_body();
    ((void (*)(void))(void *)g_pgoff)();
}

void main(void)
{
    int i;
    irq_off();
    pm_build_handlers(g_pmhandler, g_hoff, &g_badvec, &g_dummy_err, &g_dummy_cr2, &g_dummy_res, 0);
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul, 0x92, 0x00);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_hoff[i], SEL_CODE16, 0x86);
    g_pd_lin   = (g_linbase + (unsigned)(void *)g_pdblock   + 0xFFFul) & ~0xFFFul;
    g_pt_lin   = (g_linbase + (unsigned)(void *)g_ptblock   + 0xFFFul) & ~0xFFFul;
    g_test_lin = (g_linbase + (unsigned)(void *)g_testblock + 0xFFFul) & ~0xFFFul;
    g_test_off = (unsigned short)(g_test_lin - g_linbase);
    g_test_idx = (unsigned short)(g_test_lin >> 12);
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
    pm_build_stub(g_stub, g_gdtr, g_idtr, run_suite);
    testcpu_arm();
    log_str("[pfcost] begin iters="); log_dec(ITERS); log_nl();
    ((void (*)(void))(void *)g_stub)();
    log_str("[pfcost] badvec="); log_hex16(g_badvec); log_nl();
    log_str("[pfcost] end"); log_nl();
    halt_guest();
}
