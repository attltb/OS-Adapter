/*
 * tools/tests/cpu/pm/tcpudevw.c — 장치 프레임 PTE 를 «flush 없이» 갈아 끼운 뒤의 접근 (KNOWN-ANSWER 자기검사)
 *
 * 무엇을 무는가: JIT 소프트 TLB 의 장치(MMIO) 항목은 PTE 를 매 접근 되읽지 않는다 — 채움이 PTE 가 사는 프레임을
 * 쓰기 금지하고, 그 프레임에 쓰기가 오면(언제나 C 느린 길) 감시 세대가 어긋나 일반 길(PTE 되읽기)로 간다
 * (§pte-watch, jit.c 의 장치 착지 · mmu.c `tlb_dev_watch`).  이 시험이 그 규칙의 판정 축이다 — 세대 증가도,
 * 쓰기 금지도(③ 의 데우기) 빼면 문다.
 *
 * 규칙의 출처: 86Box(mem.c addreadlookup/addwritelookup)는 RAM 변환만 캐시한다 — 장치 프레임은 매 접근 다시 푼다.
 *   EMM386 이 B8000 UMB/EMS 창의 PTE 를 `rep movsd` 로 덮고 INVLPG 없이 V86 으로 돌아가는 것을 실기·86Box 가 받아
 *   준다 (메모리: project_emm386_ems_window_remap_tlb_stale).  그래서 정답은 «새 PTE 가 가리키는 RAM» 이다.
 *   HV(실 CPU TLB)는 낡은 변환을 쓸 수도 있어 골든이 될 수 없다 — tcpuirqv 처럼 JIT 레그만 돌리고 스스로 대조한다.
 *
 * 절차 (폼마다, PM16 + 페이징, CPL0):
 *   ① 시험 페이지 L 의 PTE = B8000 (VGA 텍스트 창 — 장치) · L 의 TLB 항목을 비운다 (invlpg)
 *   ② L 에 X 를 쓰고 여러 번 읽는다 — 항목이 장치로 채워지고 착지(직행)를 탄다.  읽은 값 == X 가 대조군이다.
 *   ③ RAM 페이지 R 에 마커 M 을 두고, PTE[L] = R 로 «평범한 mov» 저장 — INVLPG·CR3 없음.
 *   ④ 폼의 명령 하나로 L 에 접근한다 (mov 읽기 1·2·4 · mov 쓰기 1·2·4 · add [m],1).
 *      정답: 읽기 = M · 쓰기/RMW = R 이 바뀐다.
 * 출력: 폼마다 `[testcpu] <tag> pass|FAIL …` · `[testcpu] selfcheck P=.. F=..` · `[testcpu] end`.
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

static unsigned char  g_pdblock[8192];
static unsigned char  g_ptblock[8192];
static unsigned char  g_testblock[8192];
static unsigned char  g_rblock[8192];
static unsigned long  g_pd_lin, g_pt_lin, g_test_lin, g_r_lin;
static unsigned short g_test_off, g_test_idx, g_r_off;
static unsigned char *g_pt;

static unsigned short g_pfvec, g_pferr, g_pfresume;
static unsigned long  g_cr2;
static unsigned char  g_pmhandler[1024];
static unsigned short g_hoff[32];
static unsigned char  g_pgon[40], g_pgoff[16];
static unsigned char  g_stub[96];
static unsigned char  g_code[32];
static unsigned long  g_res;

#define VGA_FRAME 0xB8000ul

/* 폼: 명령 한 줄 (disp16 = 시험 페이지 오프셋) · 폭 · 종류 */
enum { K_RD, K_WR, K_RMW };
typedef struct { const char *tag; unsigned char kind, w; } form_t;
static const form_t g_forms[] = {
    { "rd8",  K_RD,  1 }, { "rd16", K_RD,  2 }, { "rd32", K_RD,  4 },
    { "wr8",  K_WR,  1 }, { "wr16", K_WR,  2 }, { "wr32", K_WR,  4 },
    { "rmw16", K_RMW, 2 },
};
#define NFORMS (int)(sizeof(g_forms) / sizeof(g_forms[0]))
static unsigned char  g_ok[NFORMS], g_ctl_ok[NFORMS];
static unsigned long  g_got[NFORMS], g_want[NFORMS];

/* SMC 한 줄 실행 — 명령 바이트 + (읽기면 결과를 g_res 로) + ret.  JIT 에서는 평범한 잔류 접근이다. */
static void run_code(int n) { g_code[n] = 0xC3; ((void (*)(void))(void *)g_code)(); }
static void invlpg_test(void)
{
    int n = 0;
    g_code[n++] = 0xBB; w16(&g_code[n], g_test_off); n += 2;          /* mov bx,test_off */
    g_code[n++] = 0x0F; g_code[n++] = 0x01; g_code[n++] = 0x3F;       /* invlpg [bx] */
    run_code(n);
}
static unsigned long emit_rd(unsigned char w)
{
    int n = 0;
    g_res = 0;
    if (w == 4) g_code[n++] = 0x66;
    g_code[n++] = (w == 1) ? 0xA0 : 0xA1; w16(&g_code[n], g_test_off); n += 2;   /* mov al/ax/eax,[L] */
    if (w == 4) g_code[n++] = 0x66;
    g_code[n++] = (w == 1) ? 0xA2 : 0xA3; w16(&g_code[n], (unsigned)(void *)&g_res); n += 2;   /* mov [g_res],al/ax/eax */
    run_code(n);
    return g_res;
}
static void emit_wr(unsigned char w, unsigned long v)
{
    int n = 0;
    if (w == 4) g_code[n++] = 0x66;
    g_code[n++] = (w == 1) ? 0xC6 : 0xC7; g_code[n++] = 0x06; w16(&g_code[n], g_test_off); n += 2;
    if (w == 1)      { g_code[n++] = (unsigned char)v; }
    else if (w == 2) { w16(&g_code[n], (unsigned)v); n += 2; }
    else             { w32(&g_code[n], v); n += 4; }                  /* mov byte/word/dword [L], imm */
    run_code(n);
}
static void emit_add1(void)
{
    int n = 0;
    g_code[n++] = 0x83; g_code[n++] = 0x06; w16(&g_code[n], g_test_off); n += 2; g_code[n++] = 0x01;   /* add word [L],1 */
    run_code(n);
}
static unsigned long mask_w(unsigned char w) { return w == 1 ? 0xFFul : w == 2 ? 0xFFFFul : 0xFFFFFFFFul; }
static unsigned long rd_r(unsigned char w)
{
    volatile unsigned char *r = (volatile unsigned char *)g_r_off;
    unsigned long v = r[0];
    if (w >= 2) v |= (unsigned long)r[1] << 8;
    if (w == 4) v |= ((unsigned long)r[2] << 16) | ((unsigned long)r[3] << 24);
    return v;
}

void run_suite(void)
{
    int i, k;
    unsigned char *pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void *)g_pdblock);
    g_pt = g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void *)g_ptblock);
    for (i = 0; i < 1024; i++) w32(&g_pt[i * 4], ((unsigned long)i << 12) | 0x63);   /* identity, A+D */
    for (i = 0; i < 1024; i++) w32(&pd[i * 4], 0);
    w32(&pd[0], g_pt_lin | 0x23);
    pm_build_pg(g_pgon, g_pgoff, g_pd_lin);
    ((void (*)(void))(void *)g_pgon)();

    for (i = 0; i < NFORMS; i++) {
        const form_t *f = &g_forms[i];
        unsigned long X = 0x11223344ul + (unsigned long)i * 0x01010101ul;
        unsigned long M = 0xA5C3E1F0ul ^ ((unsigned long)i << 4);
        unsigned long Y = 0x5A3C1E0Ful + (unsigned long)i;
        volatile unsigned char *r = (volatile unsigned char *)g_r_off;
        /* ① 장치로 사상 */
        w32(&g_pt[(unsigned)g_test_idx * 4], VGA_FRAME | 0x63);
        invlpg_test();
        /* ② 장치 항목을 데운다 — 쓰고 여러 번 읽는다 (대조군: 장치가 X 를 돌려준다) */
        emit_wr(2, X & 0xFFFFul);
        g_ctl_ok[i] = 1;
        for (k = 0; k < 4; k++) if ((emit_rd(2) & 0xFFFFul) != (X & 0xFFFFul)) g_ctl_ok[i] = 0;
        /* ③ R 에 마커 · PTE[L] = R — 평범한 저장, INVLPG 없음.  먼저 같은 PT 페이지의 이웃 PTE 를 같은 값으로 다시
         *    써서 PT 페이지의 TLB 항목을 데우고 장치를 한 번 더 읽는다 — 그래야 리맵 저장이 «미스(C 길)» 가 아니라
         *    «적중» 으로 나간다 (쓰기 금지가 빠지면 인라인 저장이 감시를 지나쳐 낡은 장치 변환이 산다). */
        r[0] = (unsigned char)M; r[1] = (unsigned char)(M >> 8); r[2] = (unsigned char)(M >> 16); r[3] = (unsigned char)(M >> 24);
        w32(&g_pt[((unsigned)g_test_idx + 1u) * 4], ((unsigned long)(g_test_idx + 1u) << 12) | 0x63);
        (void)emit_rd(2);   /* 데우기의 미스 쓰기가 세대를 올렸다 — 장치 항목이 감시를 다시 건다 */
        w32(&g_pt[(unsigned)g_test_idx * 4], g_r_lin | 0x63);
        /* ④ 폼 */
        if (f->kind == K_RD) {
            g_got[i]  = emit_rd(f->w) & mask_w(f->w);
            g_want[i] = M & mask_w(f->w);
        } else if (f->kind == K_WR) {
            emit_wr(f->w, Y & mask_w(f->w));
            g_got[i]  = rd_r(f->w);
            g_want[i] = Y & mask_w(f->w);
        } else {
            emit_add1();
            g_got[i]  = rd_r(2);
            g_want[i] = (M + 1ul) & 0xFFFFul;
        }
        g_ok[i] = (unsigned char)(g_got[i] == g_want[i]);
    }
    /* 제자리 — 시험 페이지를 항등으로 되돌리고 페이징을 끈다 */
    w32(&g_pt[(unsigned)g_test_idx * 4], g_test_lin | 0x63);
    invlpg_test();
    ((void (*)(void))(void *)g_pgoff)();
}

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul, 0x9A, 0x00);
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul, 0x92, 0x00);
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_hoff[i], SEL_CODE16, 0x86);
    g_pd_lin   = (g_linbase + (unsigned)(void *)g_pdblock   + 0xFFFul) & ~0xFFFul;
    g_pt_lin   = (g_linbase + (unsigned)(void *)g_ptblock   + 0xFFFul) & ~0xFFFul;
    g_test_lin = (g_linbase + (unsigned)(void *)g_testblock + 0xFFFul) & ~0xFFFul;
    g_r_lin    = (g_linbase + (unsigned)(void *)g_rblock    + 0xFFFul) & ~0xFFFul;
    g_test_off = (unsigned short)(g_test_lin - g_linbase);
    g_test_idx = (unsigned short)(g_test_lin >> 12);
    g_r_off    = (unsigned short)(g_r_lin - g_linbase);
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

    e9s("[testcpu] begin n="); e9hex(NFORMS, 2); e9s(" device-pte-remap known-answer\n");
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);
    ((void (*)(void))(void *)g_stub)();
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);

    for (i = 0; i < NFORMS; i++) {
        if (g_ok[i] && g_ctl_ok[i]) {
            P++; e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" pass\n");
        } else {
            F++;
            e9s("[testcpu] "); e9s(g_forms[i].tag); e9s(" FAIL got="); e9hex(g_got[i], 8);
            e9s(" want="); e9hex(g_want[i], 8); e9s(" ctl="); e9hex(g_ctl_ok[i], 1); e9c('\n');
        }
    }
    e9s("[testcpu] selfcheck P="); e9hex(P, 2); e9s(" F="); e9hex(F, 2); e9c('\n');
    e9s("[testcpu] end\n");
}
