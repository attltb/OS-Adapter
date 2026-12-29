/*
 * tools/tests/cpu/pm/tcpuc32.c
 *
 * ★★32 비트 «코드 세그먼트»(CS.D=1) 드라이버.
 *
 * 왜 있나.  나머지 검증 COM 은 전부 16 비트 코드 세그먼트에서 돈다 — «PM32» 클래스
 * (tcpupm32·tcpus32)도 SS.B=1 스택일 뿐 CS 는 16 이다.  CS.D=1 에서 갈리는 것 — rip 폭
 * (jcc/jmp/call/loop/flow 의 `rw`) · 기본 오퍼랜드/주소 크기 32 · 0x66/0x67 의 뜻이
 * 뒤집힘 — 은 이 드라이버(와 그 변종 tcpuc32?)가 아니면 오라클 밖이다.  Win95 가 사는
 * 모드다.
 *
 * 어떻게.  실모드 엔진(`real/testcpu.c`)을 **통째로 include** 하고 셋만 바꾼다:
 *   ① 표 — `gen-testcpu.py --class int --bits 32`: 같은 asm 을 `BITS 32` 로 조립한 것.
 *     16 비트 레지스터 폼은 0x66 을 «얻고» 32 비트 폼은 «잃는다» — CS.D=1 의 인코딩.
 *   ② 템플릿 괄호 — `TESTCPU_TMPL_ENTER/LEAVE`: 마커+템플릿 앞에 `jmp far SEL_CODE32:…`,
 *     뒤에 `jmp far SEL_CODE16:…` 를 끼운다.  프롤로그/에필로그는 16 비트 그대로라 엔진의
 *     pro/epi·시드·fold 를 한 바이트도 다시 안 적는다.  마커 사이(스냅샷 구간)는 통째로
 *     32 비트다.  폴트는 16 비트 게이트가 [IP16][CS16][FLAGS16] 을 밀고 핸들러가 IP 를
 *     `g_resume_ip`(= 되돌아오는 far jmp) 로 고쳐 `iret` → CS=SEL_CODE32 로 그 점프를 돈다.
 *   ③ 진입 — tcpumemp 와 같은 PM16 골격(pm_entry.h) + code32 서술자 하나(D=1, base=COM).
 *     DS/SS = SEL_DATA16 그대로 (B=0).  SS.B=1 곱은 tcpus32 가 든다 — 축을 섞지 않는다.
 *
 * ∴ 다른 엔진(mem·a32·ctl·str·stk)도 이 파일을 본떠 «표 + include» 두 줄이면 CS.D=1 로 온다.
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
#define TESTCPU_TABLE "testcpu_table_c32.inc"
#define TESTCPU_ENGINE_NO_MAIN
#include "../real/testcpu.c"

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
