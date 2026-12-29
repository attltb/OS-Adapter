/*
 * tools/tests/testcpu_engine.h
 *
 * Shared self-modifying executor for the real-mode TESTCPU class engines
 * (testcpu/tcpumem/tcpustr/tcpustk/tcpufpx/tcpufpu/tcpummx/tcpusse/...).  Lifts
 * the run_one / run_test / main scaffolding out of every engine so they can't
 * drift apart (the cache-guard + imm/disp patch + IRQ-free setup now apply to all
 * of them uniformly).
 *
 * An engine provides the HOOKS, then includes this LAST:
 *   - g_pro[]/g_epi[] + g_pro_len/g_epi_len, filled by build_engine()  (the SMC
 *     prologue/epilogue — engine-specific register/state setup).  g_epi captures all
 *     output regs AND the output flags to g_out (checksum path).
 *   - g_epi_light[]/g_epi_light_len — the epilogue WITHOUT the pushfd / flags-store:
 *     captures regs to g_out but leaves flags in the live RFLAGS.  The diff sweep uses
 *     it so no pushed-flags image lands in memory (→ no host-side g_out.flags compare
 *     exclusion).  Built by build_engine; engines with no EFLAGS image just alias it
 *     to g_epi.
 *   - void build_engine(void)
 *   - the seed schedule — seed_special(idx) / seed_random() + NSPECIAL / NPRNG (the
 *     checksum counts) and NSPECIAL_SWEEP / NPRNG_SWEEP (the sweep counts)
 *   - unsigned long fold_out(unsigned long h, const test_t *t)  — checksum policy
 *   - the catalog (g_tests[] / NTESTS)
 *   - optionally #define RND_MEMOFF_VALUE() — a small bounded signed displacement
 *     (engines with memory-access disp forms; keeps EA inside their scratch window)
 *
 * Everything else (codebuf assembly, the imm/disp SMC patch, the case loop, the
 * break/build/run/restore main) is shared here.
 */
#ifndef TOOLS_TESTS_TESTCPU_ENGINE_H
#define TOOLS_TESTS_TESTCPU_ENGINE_H

/* RND_MEMOFF default — engines with no memory-disp forms never hit it; a mem
 * engine overrides this BEFORE including, bounding the disp to its scratch window. */
#ifndef RND_MEMOFF_VALUE
#define RND_MEMOFF_VALUE() ((long)(imm_prng16() & 0xFF))
#endif
/* RND_ABS16 — opt-in: an engine with [disp16] absolute forms defines
 * RND_ABS16_VALUE() (the scratch window's absolute address ± jitter) before
 * including; engines without it compile the patch branch out entirely. */
#ifdef RND_ABS16_VALUE
#define TESTCPU_PATCH_ABS16(t)                                                         \
            else if ((t)->rnd_kind == RND_ABS16) {                                     \
                long v_ = RND_ABS16_VALUE();                                           \
                for (k_ = 0; k_ < (t)->rnd_sz; k_++)                                   \
                    g_codebuf[g_tmpl_base + (t)->rnd_off + k_] =                        \
                        (unsigned char)((v_ >> (k_ * 8)) & 0xFF);                      \
            }
#else
#define TESTCPU_PATCH_ABS16(t)
#endif

static unsigned char g_codebuf[224];   /* ★224: 템플릿에 CS.D=1 드라이버의 far jmp 괄호(12 B)가 얹힌다 */

/* Separate PRNG stream for the imm/disp patch, so consuming immediates doesn't
 * perturb the register/input stream (g_rng) — imm-free forms stay byte-identical.
 * Fixed seed (set in main) → identical HV/jit streams. */
static unsigned long g_imm_rng;
static unsigned int imm_prng16(void)
{
    g_imm_rng ^= g_imm_rng << 13; g_imm_rng ^= g_imm_rng >> 17; g_imm_rng ^= g_imm_rng << 5;
    return (unsigned int)(g_imm_rng & 0xFFFF);
}

/* Per-case codebuf build, shared by both executors: cache-guard (rebuild [prologue |
 * template | epilogue] only when the template changes) + the per-case imm/disp patch.
 * The patch modifies the code about to execute, so the write must share the executor's
 * function with the CALL (a split crashes under Watcom) — hence this is a macro the two
 * run_one variants expand inline rather than a function they call.  EPI/EPILEN pick the
 * epilogue (full g_epi for checksum, light g_epi_light for the diff sweep). */
static const unsigned char *g_built_tmpl = 0;
static int                   g_built_tlen = -1;
static int                   g_built_mk   = -1;   /* marker mode of the cached codebuf */
static int                   g_tmpl_base  = 0;    /* template offset in g_codebuf (= g_pro_len + START marker) */
/* MK = 0 (checksum: no markers) or 2 (sweep: a 2-byte OUT 0xE9,AL marker — E6 E9 —
 * brackets JUST the template, so the host's marker-bounded differential compares the
 * instruction-under-test alone, not the prologue/epilogue.  The immediate-port OUT
 * form preserves every register/flag (no DX/AX setup), so it can sit between the
 * input-load prologue and the template; the host tells it apart from 0xE9 debug
 * output (EE = OUT DX,AL) by the opcode form.  See project_codepatch_bp_diff_methodology. */
/* ★★«템플릿 괄호» — 템플릿 앞뒤에 드라이버가 바이트를 끼운다.
 *   CS.D=1 드라이버(`tcpuc32*`)는 여기에 **far jmp 둘**을 넣어 마커+템플릿만 32 비트 코드
 *   세그먼트에서 돌리고 프롤로그/에필로그는 16 비트 그대로 둔다 — 그래서 어느 엔진이든
 *   pro/epi 를 다시 안 적고 CS.D=1 로 옮겨진다.  기본은 아무것도 안 끼운다. */
#ifndef TESTCPU_TMPL_ENTER
#define TESTCPU_TMPL_ENTER(buf, pn) do { } while (0)
#define TESTCPU_TMPL_LEAVE(buf, pn) do { } while (0)
#endif

#define TESTCPU_BUILD_CODEBUF(t, EPI, EPILEN, MK)                                      \
    do {                                                                               \
        if ((t)->tmpl != g_built_tmpl || (t)->tlen != g_built_tlen || (MK) != g_built_mk) { \
            int i_, n_ = 0;                                                            \
            for (i_ = 0; i_ < g_pro_len;  i_++) g_codebuf[n_++] = g_pro[i_];           \
            TESTCPU_TMPL_ENTER(g_codebuf, &n_);          /* (드라이버) 코드 세그먼트 전환 */ \
            if (MK) { g_codebuf[n_++] = 0xE6; g_codebuf[n_++] = 0xE9; } /* START marker */ \
            g_tmpl_base = n_;                                                          \
            for (i_ = 0; i_ < (t)->tlen;  i_++) g_codebuf[n_++] = (t)->tmpl[i_];        \
            if (MK) { g_codebuf[n_++] = 0xE6; g_codebuf[n_++] = 0xE9; } /* END marker */ \
            g_resume_ip = (unsigned short)((unsigned)(void *)g_codebuf + n_);          \
            TESTCPU_TMPL_LEAVE(g_codebuf, &n_);          /* (드라이버) 되돌아온다 */        \
            for (i_ = 0; i_ < (EPILEN);   i_++) g_codebuf[n_++] = (EPI)[i_];           \
            g_built_tmpl = (t)->tmpl;                                                  \
            g_built_tlen = (t)->tlen;                                                  \
            g_built_mk   = (MK);                                                       \
        }                                                                              \
        if ((t)->rnd_sz) {                                                             \
            int k_;                                                                    \
            if ((t)->rnd_kind == RND_MEMOFF) {                                         \
                long v_ = RND_MEMOFF_VALUE();   /* bounded to the scratch window */    \
                for (k_ = 0; k_ < (t)->rnd_sz; k_++)                                   \
                    g_codebuf[g_tmpl_base + (t)->rnd_off + k_] =                        \
                        (unsigned char)((v_ >> (k_ * 8)) & 0xFF);                      \
            }                                                                          \
            TESTCPU_PATCH_ABS16(t)             /* [disp16] absolute (engine opt-in) */ \
            else {                             /* RND_VALUE: uniform bytes */          \
                for (k_ = 0; k_ < (t)->rnd_sz; k_++)                                   \
                    g_codebuf[g_tmpl_base + (t)->rnd_off + k_] =                        \
                        (unsigned char)(imm_prng16() & 0xFF);                          \
            }                                                                          \
        }                                                                             \
        g_fault_vec = 0xFF;                                                            \
    } while (0)

/* Both executors are compiled into EVERY engine; main() picks one at the entry break
 * from the host-set config word (read off the iodebug port), so a single .COM does both
 * the checksum oracle and the differential sweep instead of being two binaries.  The
 * host-set per-form case count (0 = engine default) overrides NPRNG / NPRNG_SWEEP. */
static unsigned g_count = 0;

/* CHECKSUM: full epilogue (g_epi captures all 7 regs + the output flags into g_out),
 * no markers; folds g_out into the per-form checksum over NSPECIAL boundary cases +
 * g_count random cases. */
/* ★codebuf «호출» — 종전은 16 비트 near call.  CS.D=1 드라이버(`tcpuc32`)는 32 비트 코드
 *   세그먼트로 far call 하는 썽크로 바꿔 끼운다.  codebuf 의 바이트 자체는
 *   엔진이 모르는 것이고, 어느 CS 에서 도나는 드라이버의 것이다. */
#ifndef TESTCPU_CALL_CODEBUF
#define TESTCPU_CALL_CODEBUF() (((void (*)(void))(void *)g_codebuf)())
#endif

static void run_one(const test_t *t)
{
    TESTCPU_BUILD_CODEBUF(t, g_epi, g_epi_len, 0);   /* 0 = no markers (checksum) */
    TESTCPU_CALL_CODEBUF();
    cld_now();    /* engines sweep DF; the epilogue captured flags already */
}

/* Form under test, visible to the engine's seed hooks — engines whose seeding
 * is form-DEPENDENT (tcpua32 inverse-solves the addressing registers from the
 * form's base/index/scale/disp shape) read this; form-agnostic engines ignore
 * it.  Set before any seed call of the form's case loop. */
static const test_t *g_cur_test;

static void run_test(const test_t *t)
{
    unsigned long h = 0x811c9dc5UL;
    unsigned i, n = g_count ? g_count : (unsigned)(NPRNG);
    int r;
    g_cur_test = t;
    for (r = 0; r < NSPECIAL; r++) { seed_special(r); run_one(t); h = fold_out(h, t); }
    for (i = 0; i < n;        i++) { seed_random();    run_one(t); h = fold_out(h, t); }
    e9s("[testcpu] "); e9s(t->tag); e9s(" cksum=");
    e9hex(h, 8); e9c('\n');
}

/* SWEEP: the codebuf itself carries the START/END markers (E6 E9) around JUST the
 * template — so the host's marker-bounded differential snapshots the full state right
 * before and right after the instruction-under-test, NOT the prologue/epilogue.  The
 * markers are register/flag-transparent (immediate-port OUT 0xE9,AL), so they sit
 * inside the codebuf without disturbing the loaded inputs or the result.  The host
 * captures the whole architectural state at the END marker (a zero-tolerance snapshot
 * diff), so the light epilogue's g_out store is redundant here and no undef mask is
 * sent — every difference is reported.  A per-form line just marks progress. */
static void run_one_diff(const test_t *t)
{
    TESTCPU_BUILD_CODEBUF(t, g_epi_light, g_epi_light_len, 2);   /* 2 = E6 E9 markers around the template */
    TESTCPU_CALL_CODEBUF();
    cld_now();    /* AFTER the END marker — the host's snapshot already saw the swept DF */
}

static void run_test_sweep(const test_t *t)
{
    unsigned i, n = g_count ? g_count : (unsigned)(NPRNG_SWEEP);
    int r;
    g_cur_test = t;
    for (r = 0; r < NSPECIAL_SWEEP; r++) { seed_special(r); run_one_diff(t); }
    for (i = 0; i < n;              i++) { seed_random();    run_one_diff(t); }
    e9s("[testcpu_diff] "); e9s(t->tag); e9c('\n');
}

/* in_byte + PIC IMR: a flag-LOAD form (POPF/POPFD/SAHF/...) may now seed IF=1 in its
 * source operand (the old TF/DR oracle forced IF=0).  irq_off (IF=0) + tsc_pause stop
 * NEW IRQs, but an IRQ left LATCHED in the PIC IRR from before irq_off would deliver the
 * instant a form opens IF and would derail the marker-bounded region.  Masking the IMR
 * holds it; saved/restored for DOS. */
extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];
#define PIC1_IMR 0x21
#define PIC2_IMR 0xA1

/* A PM/V86 harness that reuses the case-gen (run_one/run_test/BUILD_CODEBUF) but
 * enters its target mode through its own stub defines TESTCPU_ENGINE_NO_MAIN
 * before including this header, and supplies its own main() + run_suite() (the
 * real-mode main below installs the IVT fault handlers and never leaves real
 * mode, so it can't drive a mode excursion).  Real-mode engines don't define it
 * and get this main unchanged. */
/* ★폼 필터 (호스트의 `TESTCPU=…,only=<조각>`).  빈 문자열 = 전 폼. */
static char g_only[9];

/* 태그가 조각을 «품는가» — 부분문자열.  `shld` 로 shld 계열만, `32` 로 32비트 폼만
 * 고를 수 있게 접두사가 아니라 부분문자열로 둔다. */
static int tag_has(const char *tag, const char *pat)
{
    int i, j;
    if (!pat[0]) return 1;
    for (i = 0; tag[i]; i++) {
        for (j = 0; pat[j] && tag[i + j] && tag[i + j] == pat[j]; j++) ;
        if (!pat[j]) return 1;
        if (!tag[i + j]) break;
    }
    return 0;
}

#ifndef TESTCPU_ENGINE_NO_MAIN
void main(void)
{
    int i;
    unsigned cfg, sweep;
    unsigned char imr1_save, imr2_save;
    /* This oracle verifies INSTRUCTION correctness; IRQ delivery is a SEPARATE
     * concern.  Run the suite interrupt-free: irq_off (IF=0) before the break (so
     * it holds the instant the run switches to the JIT) masks any IRQ, and
     * tsc_pause freezes the guest clock so no PIT/RTC IRQ is generated — otherwise a
     * timer IRQ fires mid-run and the JIT vectors it into the BIOS, halting
     * the test on an unrelated path.  Both restored at the end for DOS. */
    irq_off();
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);   /* hold any latched IRQ */
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);        /* entry BREAK (qrun --bp) */
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);    /* freeze guest time */

    /* Run mode + count, set by the host (`chk-cmd testcpu-cfg`) while we were halted at
     * the BREAK above: bit15 sweep/checksum, bits14..0 per-form count (0 = default). */
    cfg = in_word(DBG_IODEBUG);
    sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;

    /* ★★폼 «필터» (2026-08-31) — `TESTCPU=…,only=<태그 조각>` 이 온다.
     * 슬라이스 하나를 볼 때 177 폼을 다 돌 이유가 없다.  태그로 고르는 이유는
     * 인덱스가 표와 함께 조용히 어긋나기 때문이다 (표가 자라면 다른 폼을 가리킨다). */
    { int wi_;
      for (wi_ = 1; wi_ <= 4; wi_++) {
          unsigned w_;
          out_word(DBG_IODEBUG, DBG_SEL_CMD + wi_);
          w_ = in_word(DBG_IODEBUG);
          g_only[(wi_ - 1) * 2]     = (char)(w_ & 0xFFu);
          g_only[(wi_ - 1) * 2 + 1] = (char)((w_ >> 8) & 0xFFu);
      }
      g_only[8] = 0;
      out_word(DBG_IODEBUG, DBG_SEL_CMD);          /* 선택자를 구성 워드로 되돌린다 */
    }

    build_engine();
#ifdef ENGINE_SETUP
    ENGINE_SETUP();                /* per-engine one-shot setup (e.g. tcpusse's
                                    * enable_sse: CR0.EM/TS clear + CR4.OSFXSR —
                                    * dropped in the engine unification, which
                                    * silently turned every SSE form into #UD) */
#endif
    g_mv_markers = sweep;          /* sweep: the fault handler emits an END marker too */
    install_fault_handlers();      /* capture synchronous faults (DIV/0, #UD, …) */
    g_rng = 0x12345678UL;          /* fixed seed: VM and jit run identical streams */
    g_imm_rng = 0x9E3779B9UL;      /* distinct fixed seed for the imm/disp patch stream */

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    e9s(sweep ? " sweep count=" : " cksum count=");
    e9hex(g_count ? g_count : (sweep ? (unsigned)NPRNG_SWEEP : (unsigned)NPRNG), 4);
    if (g_only[0]) { e9s(" only="); e9s(g_only); }
    e9c('\n');
    { int nran_ = 0;
      for (i = 0; i < NTESTS; i++) {
          if (!tag_has(g_tests[i].tag, g_only)) continue;
          nran_++;
          /* ★★폼 이름을 «돌기 전에» 찍는다.  스윕의 완료 줄(`[testcpu_diff]`)은
           * 폼이 «끝나야» 나오므로, 폼 하나가 멎으면 **어느 폼인지조차 안 남는다**.
           * 실측(2026-08-31): `ONLY=divb` 가 부분문자열이라 `idivb` 까지 골랐고,
           * 멎은 것은 idivb 인데 로그에는 아무 폼 이름도 없어 한참 헤맸다. */
          e9s("[testcpu] run "); e9s(g_tests[i].tag); e9c('\n');
          if (sweep) {
              /* ★차분 스윕으로 비교 불가인 폼은 «조용히» 빼지 않는다 — 왜 빠졌는지
               * 로그에 남긴다 (test_t.nosweep 의 주석이 이유다). */
              if (g_tests[i].nosweep) { e9s("[testcpu] "); e9s(g_tests[i].tag);
                                        e9s(" sweep-skip=hv-replay-cannot-hold-x87-ptrs\n"); }
              else run_test_sweep(&g_tests[i]);  /* per-case host-side differential */
          }
          else       run_test(&g_tests[i]);        /* per-form checksum */
      }
      /* ★★필터가 «하나도» 안 맞으면 그건 오타이지 통과가 아니다.  안 찍으면
       *   「0 폼 돌고 미스매치 0」이 **깨끗한 통과처럼** 읽힌다. */
      e9s("[testcpu] ran="); e9hex((unsigned)nran_, 3);
      if (!nran_) e9s(" ★FILTER-MATCHED-NOTHING");
      e9c('\n');
    }
    e9s("[testcpu] end\n");

    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);   /* unfreeze guest clock */
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);   /* restore PIC for DOS */
    irq_on();                      /* restore IF for DOS */
    restore_fault_handlers();      /* leave DOS's IVT as we found it */
}
#endif /* !TESTCPU_ENGINE_NO_MAIN */

#endif /* TOOLS_TESTS_TESTCPU_ENGINE_H */
