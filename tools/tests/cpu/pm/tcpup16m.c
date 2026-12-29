/*
 * tools/tests/cpu/pm/tcpup16m.c — **PM16 드라이버**(CS.D=0 보호 모드, CPL0), mem (메모리 피연산자) 카탈로그.
 *
 * ★`tcpup16.c` 의 형제다: 같은 PM16 골격에 엔진만 `../real/tcpumem.c`.
 *   유도 카탈로그가 붙은 mem 표(360 폼)에 `tcpumemp` 의 PM 폴트 부속(페이징·A/D·span 표)
 *   까지 얹으면 tiny 모델 DGROUP 64 K 를 넘긴다 (E2020, +1.9 K).  ∴ 표 전체를 도는 «얇은» 드라이버를 따로 두고, `tcpumemp` 는
 *   PM 폴트 부속의 축으로만 남긴다 (그쪽 표는 유도 폼을 뺀다).
 * ★PM 진입 직후 LDTR 을 널로 (`pm_lldt_null`) — TI=1 무작위 선택자의 비결정성 (pm_entry.h).
 */
#include "testcpu_common.h"
#include "pm_entry.h"         /* read_cs, set_desc/gate, put_pseudo, pm_build_stub,
                               * pm_build_faultvec_handlers, pm_lldt_null */

#define SEL_CODE16 0x08
#define SEL_DATA16 0x10
#define SEL_FS16   0x18   /* data16, base = COM-16 — str 엔진의 «FS = DS-1» (tcpuc32s 와 같다) */

/* 표 · 엔진 통째로 (실모드 main 은 뺀다 — 아래가 PM 진입을 든다) */
#define TESTCPU_ENGINE_NO_MAIN
#include "../real/tcpumem.c"

/* PM16 진입 골격 */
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
    set_desc(&g_gdt[SEL_FS16],   g_linbase - 16ul, 0xFFFFul, 0x92, 0x00); /* FS = «DS-1» (base-16) */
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
    pm_build_faultvec_handlers(g_pmfhandler, g_hoff, (void *)&g_fault_vec,
                               (void *)&g_resume_ip, (int)g_sweep);
    build_tables();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    e9s(g_sweep ? " sweep count=" : " cksum count=");
    e9hex(g_count ? g_count : (g_sweep ? (unsigned)NPRNG_SWEEP : (unsigned)NPRNG), 4);
    e9s(" pm16"); e9c('\n');

    ((void (*)(void))(void *)g_stub)();         /* real -> PM16 -> run_suite -> real */

    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);
    irq_on();
}
