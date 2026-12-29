/*
 * tools/tests/testcpu_common.h
 *
 * Shared scaffolding for the TESTCPU oracle COMs (testcpu.c = registers,
 * tcpumem.c = memory operands, tcpustr.c = string ops).  Each COM is a single
 * translation unit that includes this header, so the `static` helpers here are
 * private to that COM — no link conflicts.  What lives here is engine-
 * INDEPENDENT: 0xE9 logging, the defined-FLAGS bits, the fixed-seed PRNG, the
 * checksum fold, and the synchronous-fault capture (real-mode IVT handler).
 *
 * What each COM keeps for itself: its register frame, the SMC engine
 * (build_engine / run_one with its own prologue/epilogue), set_inputs, fold_out,
 * run_test, the generated instruction table, and main().  run_one sets
 * g_resume_ip (the epilogue address) before each call so a fault resumes there.
 */
#ifndef TOOLS_TESTS_TESTCPU_COMMON_H
#define TOOLS_TESTS_TESTCPU_COMMON_H

#include "test_lib.h"

/* ---- 0xE9 logging ------------------------------------------------------- */
static void e9c(unsigned char c) { out_byte(DBG_E9, c); }
static void e9s(const char *s)   { while (*s) e9c((unsigned char)*s++); }
static void e9hex(unsigned long v, int digits)
{
    while (digits-- > 0) {
        unsigned char d = (unsigned char)((v >> (digits * 4)) & 0xF);
        e9c(d < 10 ? (unsigned char)('0' + d) : (unsigned char)('a' + d - 10));
    }
}

/* ---- defined FLAGS bits ------------------------------------------------- */
#define F_CF 0x0001u
#define F_PF 0x0004u
#define F_AF 0x0010u
#define F_ZF 0x0040u
#define F_SF 0x0080u
#define F_OF 0x0800u
/* arithmetic bits both jit and VM compute; everything else held constant. */
#define F_DEFINED (F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF)

/* ---- deterministic PRNG (xorshift32) — fixed seed so VM and jit run the
 * identical stream; ~1/4 of operands are blended boundary values. ---------- */
static unsigned long g_rng;
static unsigned int prng16(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5;
    return (unsigned int)(g_rng & 0xFFFF);
}
static const unsigned short g_bound[] = {
    0x0000, 0x0001, 0xFFFF, 0x7FFF, 0x8000, 0x0002, 0x00FF,
    0xFF00, 0x55AA, 0xAA55, 0x0080, 0x007F, 0x8001, 0x4000,
};
#define NBOUND (int)(sizeof(g_bound) / sizeof(g_bound[0]))
static unsigned short rand_operand(void)
{
    if ((prng16() & 3) == 0) return g_bound[prng16() % NBOUND];
    return (unsigned short)prng16();
}

/* ---- differential-oracle (sweep) case counts ---------------------------- *
 * The marker-bounded sweep compares the FULL architectural state — every GPR,
 * the flags, dirtied memory — after EACH case (run mode picked at the entry break
 * via `chk-cmd testcpu-cfg sweep`).  A register swap / shared-register bug therefore
 * surfaces on any
 * case where the involved registers merely hold distinct values; the boundary
 * edge-coverage that the checksum oracle needs is irrelevant here (worse, the
 * checksum's symmetric prologue-load / epilogue-store can CANCEL a consistent
 * swap — exactly the blind spot the sweep closes).  So the sweep drops the boundary
 * cross-product entirely and runs just a few fixed-seed random cases per form,
 * keeping the per-case full-state capture tractable.
 *   LIGHT_N      — fast classes (register/mem/str/stk/ctl/mmx): < 10 / form
 *   LIGHT_N_SLOW — slow classes (FPU/SSE/FPX, which fall back to the VM): < 5
 * Each engine references these from its NPRNG_SWEEP (and caps any boundary phase).
 * Always defined now: a single unified .COM picks checksum vs sweep at runtime, so it
 * compiles both the large checksum counts and these small sweep counts. */
#define LIGHT_N       8
#define LIGHT_N_SLOW  4

/* ---- FNV-1a fold of a 32-bit output value (low half then high half) ------ */
static unsigned long fold(unsigned long h, unsigned long v)
{
    h ^= (v & 0xFFFFUL);         h *= 0x01000193UL;
    h ^= ((v >> 16) & 0xFFFFUL); h *= 0x01000193UL;
    return h & 0xFFFFFFFFUL;
}

/* ---- synchronous fault capture ----------------------------------------- *
 * Install real-mode IVT handlers for the instruction-fault vectors (#DE/#OF/
 * #BR/#UD/#NM); on a fault the handler records the vector in g_fault_vec,
 * redirects the resume IP to g_resume_ip (the epilogue), and IRETs — AX is
 * preserved so the captured post-fault state is the true architectural value.
 * Vectors 8-15 are hardware IRQs (and vec 13 the #GP/IRQ5 ambiguity), so #GP/
 * #SS/#PF stay for the PM/V86 COMs.  Emitted as raw bytes (not a Watcom
 * __interrupt) — a real-mode INT preserves segment registers, so the handler
 * runs with DS = our tiny-model segment and near accesses work.
 *
 * TESTCPU_HOOK_GP (per-engine opt-in, BEFORE including this header): also hook
 * vector 13 (#GP).  The IRQ5 ambiguity is moot under this suite's run
 * conditions — irq_off holds IF=0 and tsc_pause stops PIT/RTC generation, so
 * nothing can deliver IRQ5 — and a #GP-capable engine (tcpua32: segment-limit
 * mishaps in its unreal-mode bring-up) folds the vector instead of hanging in
 * DOS's default handler. */
#ifdef TESTCPU_HOOK_GP
#define NFVEC 6
static const unsigned char g_fvec[NFVEC] = { 0, 4, 5, 6, 7, 13 };
#else
#define NFVEC 5
static const unsigned char g_fvec[NFVEC] = { 0, 4, 5, 6, 7 };
#endif
static volatile unsigned char g_fault_vec;     /* 0xFF = no fault this run    */
static unsigned short         g_resume_ip;     /* near IP to resume at on fault */
static unsigned char          g_fhandler[96];
static unsigned short         g_ivt_save[NFVEC * 2];
static int                    g_mv_markers = 0; /* sweep: emit an END marker (E6 E9) at the
                                                 * fault-handler entry so a faulting test ends its
                                                 * marker-bounded region at the delivery point */

extern void cli_int(void);
#pragma aux cli_int = "cli";
extern void sti_int(void);
#pragma aux sti_int = "sti";
/* DF=0 restore — engines sweep DF through the input flags (popf in the
 * prologue, no forced CLD: backward string movement is a verification target),
 * so the executor CLDs after each case before any harness C code runs (the
 * Watcom runtime assumes DF=0). */
extern void cld_now(void);
#pragma aux cld_now = "cld";

static void install_fault_handlers(void)
{
    int n = 0, i;
    unsigned hbase  = (unsigned)(void *)g_fhandler;
    unsigned common = hbase + n;
    unsigned short __far *ivt = (unsigned short __far *)0;   /* 0000:0000 */
    unsigned short seg;
    unsigned off;

    /* common tail: [sweep: OUT 0xE9,AL END marker] push ax; push bp; mov bp,sp;
     *              mov ax,[g_resume_ip]; mov [bp+4],ax; pop bp; pop ax; iret (IP at [bp+4])
     * `common` (the stub jump target, set above) points at the marker, so a faulting test
     * ends its marker-bounded region HERE — at the fault-delivery point, exception frame
     * live — and the host snapshots jit-vs-HV delivery.  Register-transparent: the
     * resume/iret is unaffected.  Checksum mode (g_mv_markers=0) omits the marker. */
    if (g_mv_markers) { g_fhandler[n++] = 0xE6; g_fhandler[n++] = 0xE9; }  /* OUT 0xE9,AL (END) */
    g_fhandler[n++] = 0x50;                          /* push ax        */
    g_fhandler[n++] = 0x55;                          /* push bp        */
    g_fhandler[n++] = 0x8B; g_fhandler[n++] = 0xEC;  /* mov bp,sp      */
    g_fhandler[n++] = 0xA1;                          /* mov ax,[imm16] */
    off = (unsigned)&g_resume_ip; g_fhandler[n++] = off & 0xFF; g_fhandler[n++] = off >> 8;
    g_fhandler[n++] = 0x89; g_fhandler[n++] = 0x46; g_fhandler[n++] = 0x04; /* mov [bp+4],ax */
    g_fhandler[n++] = 0x5D;                          /* pop bp         */
    g_fhandler[n++] = 0x58;                          /* pop ax         */
    g_fhandler[n++] = 0xCF;                          /* iret           */

    seg = read_ds();   /* tiny model: CS == DS == SS == ES */
    cli_int();
    for (i = 0; i < NFVEC; i++) {
        unsigned stub = hbase + n;
        int rel;
        g_fhandler[n++] = 0xC6; g_fhandler[n++] = 0x06;       /* mov byte [imm16],imm8 */
        off = (unsigned)&g_fault_vec; g_fhandler[n++] = off & 0xFF; g_fhandler[n++] = off >> 8;
        g_fhandler[n++] = g_fvec[i];
        rel = (int)common - (int)(hbase + n + 2);             /* jmp rel8 -> common */
        g_fhandler[n++] = 0xEB; g_fhandler[n++] = (unsigned char)(rel & 0xFF);
        g_ivt_save[i * 2 + 0] = ivt[g_fvec[i] * 2 + 0];
        g_ivt_save[i * 2 + 1] = ivt[g_fvec[i] * 2 + 1];
        ivt[g_fvec[i] * 2 + 0] = (unsigned short)stub;
        ivt[g_fvec[i] * 2 + 1] = seg;
    }
    sti_int();
}

static void restore_fault_handlers(void)
{
    unsigned short __far *ivt = (unsigned short __far *)0;
    int i;
    cli_int();
    for (i = 0; i < NFVEC; i++) {
        ivt[g_fvec[i] * 2 + 0] = g_ivt_save[i * 2 + 0];
        ivt[g_fvec[i] * 2 + 1] = g_ivt_save[i * 2 + 1];
    }
    sti_int();
}

/* Catalog descriptor — one row per form (generated into testcpu_table*.inc).
 * rnd_off/rnd_sz/rnd_kind describe a trailing random imm/disp field the harness
 * patches per case (rnd_sz=0 = none).  Defined HERE so every class engine shares
 * the same layout as the generated tables, which always carry the rnd columns. */
#define RND_VALUE   0   /* uniform — shift count, imul imm, LEA disp (no fault) */
#define RND_MEMOFF  1   /* memory-access disp — sample weighted to a buffer window */
#define RND_ABS16   2   /* [disp16] absolute address — engine supplies the scratch
                         * window address (± jitter) via RND_ABS16_VALUE(); needed
                         * because an absolute operand can't ride a register anchor */

typedef struct {
    const char         *tag;
    const unsigned char *tmpl;
    int                  tlen;
    unsigned int         undef;    /* output-flag bits left architecturally undefined */
    unsigned char        rnd_off;  /* offset of the random imm/disp field within tmpl */
    unsigned char        rnd_sz;   /* size in bytes (0 = none) */
    unsigned char        rnd_kind; /* RND_VALUE / RND_MEMOFF — sampling strategy */
    /* ★★「이 폼은 차분 스윕으로 **비교할 수 없다**」.  체크섬은 두 레그가 같은
     * 역사를 갖지만, 스윕은 HV 레그가 **스냅샷에서 한 명령만 재생**한다 — 그래서
     * 재생 레그가 «가질 길이 없는» 상태를 읽는 명령은 정의상 갈린다.  오늘 그것은
     * x87 의 내부 포인터 레지스터(FIP/FCS/FOP/FDP/FDS)이고, 64비트 호스트 실리콘이
     * 그것을 기록도 fxsave round-trip 도 안 해 우리 스냅샷이 나를 수 없다
     * (jit/fpu.c 머리말).  ★«실패» 가 아니라 «측정 불가» 다: 조용히 빼지 않고
     * 로그에 `sweep-skip` 한 줄을 남긴다. */
    unsigned char        nosweep;
} test_t;

#endif /* TOOLS_TESTS_TESTCPU_COMMON_H */
