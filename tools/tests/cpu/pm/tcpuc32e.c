/*
 * tools/tests/cpu/pm/tcpuc32e.c — CS.D=1 드라이버, SSE 카탈로그 (x87/SIMD 의 CS.D=1 열).
 *
 * ★`tcpuc32.c` 의 «표 + include 두 줄» 변종이다 — 모양·근거는 그 파일
 *   머리말.  엔진은 `../real/tcpustk.c` 를 통째로 include 한다.
 */
#include "testcpu_common.h"
#include "pm_entry.h"         /* read_cs, set_desc/gate, put_pseudo, pm_build_stub,
                               * pm_build_faultvec_handlers */

#define SEL_CODE16 0x08
#define SEL_DATA16 0x10
#define SEL_CODE32 0x18

/* ② 템플릿 괄호 — 엔진의 BUILD_CODEBUF 가 부른다 (include 앞에 있어야 한다). */
static void c32_enter(unsigned char *b, int *pn)
{
    int n = *pn;
    unsigned tgt = (unsigned)(void *)b + (unsigned)(n + 5);   /* 이 점프 바로 뒤 */
    b[n++] = 0xEA;                                            /* jmp far ptr16:16 (16 비트 코드) */
    b[n++] = (unsigned char)(tgt & 0xFF); b[n++] = (unsigned char)(tgt >> 8);
    b[n++] = SEL_CODE32; b[n++] = 0;
    *pn = n;
}
static void c32_leave(unsigned char *b, int *pn)
{
    int n = *pn;
    unsigned tgt = (unsigned)(void *)b + (unsigned)(n + 7);   /* 이 점프 바로 뒤 (에필로그) */
    b[n++] = 0xEA;                                            /* jmp far ptr16:32 (32 비트 코드) */
    b[n++] = (unsigned char)(tgt & 0xFF); b[n++] = (unsigned char)(tgt >> 8);
    b[n++] = 0; b[n++] = 0;
    b[n++] = SEL_CODE16; b[n++] = 0;
    *pn = n;
}
#define TESTCPU_TMPL_ENTER(buf, pn) c32_enter((buf), (pn))
#define TESTCPU_TMPL_LEAVE(buf, pn) c32_leave((buf), (pn))

/* ① 표 · 엔진 통째로 (실모드 main 은 뺀다 — 아래가 PM 진입을 든다) */
#define TESTCPU_TABLE "testcpu_table_c32e.inc"
#define TESTCPU_ENGINE_NO_MAIN
#include "../real/tcpusse.c"

/* ③ PM16 진입 골격 */
static unsigned char  g_gdt[8 * 4];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;
static unsigned char  g_stub[96];
static unsigned char  g_pmfhandler[1024];
static unsigned short g_hoff[32];
static unsigned       g_sweep;

void run_suite(void);
void run_suite(void)
{
    int i;
    pm_lldt_null();                 /* ★TI=1 선택자는 언제나 #GP — pm_entry.h 참조 */
    g_mv_markers = g_sweep;
    g_rng     = 0x12345678UL;
    g_imm_rng = 0x9E3779B9UL;
    for (i = 0; i < NTESTS; i++) {
        if (!tag_has(g_tests[i].tag, g_only)) continue;
        e9s("[testcpu] run "); e9s(g_tests[i].tag); e9c('\n');
        if (g_sweep) {
            /* ★nosweep 폼(x87 env 저장 — HV 재생 레그가 내부 포인터를 못 든다)은 엔진 main 과 같이 건너뛴다 */
            if (g_tests[i].nosweep) { e9s("[testcpu] "); e9s(g_tests[i].tag);
                                      e9s(" sweep-skip=hv-replay-cannot-hold-x87-ptrs\n"); }
            else run_test_sweep(&g_tests[i]);
        }
        else         run_test(&g_tests[i]);
    }
}

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul,  0x9A, 0x00);   /* code16 CPL0 */
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul,  0x92, 0x00);   /* data16 CPL0 */
    set_desc(&g_gdt[SEL_CODE32], g_linbase, 0xFFFFFul, 0x9A, 0x40);   /* ★code32 CPL0 — D=1 */
    for (i = 0; i < 32; i++) set_gate(&g_idt[i * 8], g_hoff[i], SEL_CODE16, 0x86);
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}

static void build_stub(void) { pm_build_stub(g_stub, g_gdtr, g_idtr, run_suite); }

void main(void)
{
    unsigned cfg;
    unsigned char imr1_save, imr2_save;
    irq_off();
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;
    { int wi_;                                       /* 폼 필터 (엔진 main 과 같다) */
      for (wi_ = 1; wi_ <= 4; wi_++) {
          unsigned w_;
          out_word(DBG_IODEBUG, DBG_SEL_CMD + wi_);
          w_ = in_word(DBG_IODEBUG);
          g_only[(wi_ - 1) * 2]     = (char)(w_ & 0xFFu);
          g_only[(wi_ - 1) * 2 + 1] = (char)((w_ >> 8) & 0xFFu);
      }
      g_only[8] = 0;
      out_word(DBG_IODEBUG, DBG_SEL_CMD);
    }

    build_engine();
#ifdef ENGINE_SETUP
    ENGINE_SETUP();                /* ★엔진의 1 회 설정 (tcpusse 의 enable_sse: CR0.EM/TS 클리어 + CR4.OSFXSR) —
                                    *   실모드 main 만 부르므로 모드 드라이버가 여기서 부르지 않으면 SSE 가 전부 #UD 다 */
#endif
    pm_build_faultvec_handlers(g_pmfhandler, g_hoff, (void *)&g_fault_vec,
                               (void *)&g_resume_ip, (int)g_sweep);
    build_tables();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    e9s(g_sweep ? " sweep count=" : " cksum count=");
    e9hex(g_count ? g_count : (g_sweep ? (unsigned)NPRNG_SWEEP : (unsigned)NPRNG), 4);
    e9s(" cs32"); e9c('\n');

    ((void (*)(void))(void *)g_stub)();         /* real -> PM16 -> run_suite -> real */

    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
