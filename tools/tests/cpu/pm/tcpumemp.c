/*
 * tools/tests/cpu/pm/tcpumemp.c
 *
 * Memory-operand correctness in PROTECTED MODE — the PM (SS.B=0, 16-bit) arm of
 * the axis-1 memory-access oracle (DESIGN-TESTCPU-MODES §4 axis 1).  It runs the
 * SAME mode-independent CLS_MEM instruction catalog as the real-mode tcpumem
 * (tools/tests/cpu/shared/testcpu_table_mem.inc, promoted to shared/ for exactly
 * this second consumer), but the memory operand is resolved through a PM data
 * DESCRIPTOR (base+limit+type) instead of real mode's base=sel<<4 no-check path.
 * Even with no fault, that exercises a DISTINCT JIT path — the PM
 * logical->linear segment walk / limit-type check returning OK — against the HV
 * golden.  (The catalog's own arithmetic faults — #DE from DIV/0, #BR from BOUND
 * — are still DEFINED outcomes folded into the checksum, captured by a PM-IDT
 * fault handler exactly as the real engine's IVT handler does; see g_pmfhandler.)
 * The PROTECTED-MODE fault sub-cases (descriptor limit #GP, RO-write #GP,
 * expand-down, #SS, and paging #PF) layer on top in later increments.
 *
 * Reuse: the case-generation machinery (per-case codebuf assembly, the RND
 * imm/disp patch, the checksum/sweep loops) is mode-INDEPENDENT, so it comes
 * from the shared testcpu_engine.h exactly as the real engine uses it — this TU
 * only defines TESTCPU_ENGINE_NO_MAIN to suppress the engine's real-mode main()
 * and supplies its own PM16 entry (via pm_entry.h) + run_suite().  The engine
 * hooks (build_engine prologue/epilogue, seed schedule, fold_out) are ported
 * verbatim from tcpumem.c — the instruction bytes and their seeding do not
 * change with the mode; only the descriptor the access resolves through does.
 *
 * STATUS (2026-07-08): PASSING — all 71 forms golden(HV) == pure-jit
 * byte-identical (CKSUM-PASS gap=0) + SWEEP-PASS.  Bringing it up surfaced one
 * axis-1 jit gap the oracle exists to find: `bound` #BR delivery in PM
 * returned STEP_FALLBACK (fixed — ih_bound now vectors #BR through the IDT gate;
 * commit deliver-BOUND-#BR).  The catalog's own arithmetic faults (#DE from
 * DIV/0, #BR from BOUND) are DEFINED outcomes captured by the PM-IDT handler
 * (g_pmfhandler).  The PROTECTED-MODE descriptor-fault sub-cases (descriptor
 * limit #GP, RO-write #GP, expand-down, #SS, paging #PF) layer on in later
 * increments — those tighten DS/SS beyond the flat data16 this base run uses.
 * Increments ①(descriptor-limit #GP) ②(RO-write #GP) ③(expand-down #GP)
 * ④(SS-relative #SS) ⑤(paging #PF, CPL0) ⑥(A/D writeback) and ⑦(page-span) are
 * implemented (gpl_/ro_/ed_/stk_/pf_/ad_/sp_ forms).  ⑤ turns PG on for its phase
 * (base + ①-④ stay unpaged); ⑥ reuses that PG-on window (present+RW PTEs with a
 * swept initial A/D, folding the walk's A/D writeback into the checksum); ⑦ also
 * reuses it — a word/dword access straddling a 4 KB boundary, driving the
 * PG_FALLBACK -> lin_read/write_split per-byte path, with the 2nd page remapped
 * to a non-adjacent frame (so split != contiguous is observable) and its PTE
 * swept (not-present / RO-write faults, present resolves).  #AC (⑧) layers on
 * next.  The page-span far-POINTER load is a SEPARATE harness (tcpuspan.c); this
 * is the general mem-operand span.  The U/S=1 leg
 * (CPL3 accessing a supervisor page) is a SEPARATE harness's job — a distinct
 * privilege axis; the whole PM trip here runs at CPL0, invariant for ①-④'s limit
 * checks and covering the P/RW error-code bits + CR2 for ⑤.
 * (`testcpu-pivot-campaign.sh` does not list tcpumemp in its default classes.)
 */
#include "testcpu_common.h"   /* e9 logging, F_* flags, PRNG, fold, fault capture */
#include "pm_entry.h"         /* read_cs, set_desc/gate, put_pseudo, w16, PM stub */

/* undef-mask shorthands referenced by the generated catalog. */
#define MUL_UNDEF (F_SF | F_ZF | F_AF | F_PF)
#define SHF_UNDEF (F_AF | F_OF)
#define DIV_UNDEF (F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF)
#define BSF_UNDEF (F_CF | F_OF | F_SF | F_AF | F_PF) /* BSF/BSR: only ZF defined (bsf_m/bsr_m mem forms) */
#define DAA_UNDEF (F_OF)
#define BT_UNDEF  (F_OF | F_SF | F_AF | F_PF)

/* ---- descriptor tables (code16/data16 at COMseg<<4, mirroring real mode) --- *
 * SEL_TIGHT is a fourth data descriptor used ONLY by the descriptor-fault sub-
 * cases (axis-1 increment ①): same base as data16 but a per-case-swept LIMIT, so
 * a memory-operand access whose offset exceeds it raises #GP(0).  It is loaded
 * into ES (not DS) and the fault-forms reach it via an ES-override (0x26): the
 * PM-IDT fault handler writes its capture globals (g_fault_vec/g_resume_ip)
 * through DS, so DS MUST stay flat while a #GP is delivered — else the handler's
 * own store re-faults and cascades to #DF/triple-fault.  Narrowing ES leaves the
 * handler's DS path intact while exercising the identical logical->linear limit
 * check (ES is a data segment).  The base catalog never touches ES.
 *
 * SEL_RO (increment ②) is a flat READ-ONLY data descriptor (access 0x90: P=1,
 * S=1, data, W=0) — reads through it resolve, a WRITE raises #GP(0).  Also loaded
 * into ES, reached via the same 0x26 override.
 *
 * SEL_ED (increment ③) is an EXPAND-DOWN writable data descriptor (access 0x96:
 * P=1, S=1, data, E=1, W=1).  Its limit is a LOWER bound — valid offsets are
 * (limit, 0xFFFF]; the limit is swept per case (set_ed_limit) so an access at
 * scratch+CENTER lands just inside or just below it.  Also loaded into ES.
 *
 * SEL_STK (increment ④) is ALSO an expand-down writable data descriptor (access
 * 0x96), but it is loaded into SS (not ES) — the fault-forms reach it via a
 * BP-relative operand ([bp], whose DEFAULT segment is SS, no override), so the
 * logical->linear check runs with seg_idx == SS and a limit violation raises
 * #SS(12) instead of #GP(13) (jit seg_limit_vec's (seg_idx==SS)?12:13 branch).
 * EXPAND-DOWN is essential here: SS is the live stack, so its limit must be a
 * LOWER bound — SP sits in the HIGH valid region (>(swept)limit) so the prologue/
 * epilogue pushes AND the CPU's #SS fault-frame push all stay in range, while the
 * LOW data offset (bp = scratch+CENTER, at/below the swept limit) is what faults.
 * A narrowed EXPAND-UP SS would instead poison the high SP region and the fault-
 * frame push would itself re-fault -> #DF.  DS stays flat throughout (the handler
 * captures through DS), so the fault delivers cleanly.  Safe by .COM layout: the
 * stack sits at the segment top and statics (scratch) well below it, so
 * scratch+CENTER << SP with many KB of margin. */
#define SEL_CODE16 0x08
#define SEL_DATA16 0x10
#define SEL_TIGHT  0x18
#define SEL_RO     0x20
#define SEL_ED     0x28
#define SEL_STK    0x30
static unsigned char  g_gdt[8 * 8];
static unsigned char  g_idt[8 * 32];
static unsigned char  g_gdtr[6];
static unsigned char  g_idtr[6];
static unsigned long  g_linbase;
static unsigned char  g_stub[96];

/* PM fault capture: the CLS_MEM catalog raises #DE (DIV by 0) / #BR (BOUND) on
 * some seeds — DEFINED outcomes the engine folds via g_fault_vec (a BYTE) +
 * g_resume_ip (both in testcpu_common.h).  A PM-IDT handler per vector records
 * them and resumes at the epilogue, exactly as the real engine's IVT handler. */
static unsigned char  g_pmfhandler[1024];
static unsigned short g_hoff[32];

/* ---- data-register frame + scratch (ported from tcpumem.c) -------------- */
typedef struct { unsigned long eax, ecx, edx; unsigned short flags, si, di; } regs_t;
static regs_t g_in;
static regs_t g_out;

#define IDX_BOUND 16
#define SCR_CENTER  64
#define WIN_LO      48
#define WIN_HI      112
static unsigned char g_scratch[256];

/* Descriptor-fault sub-case state (increment ①).  When g_fault_mode is set, the
 * per-case seeding narrows SEL_TIGHT's limit around g_ftarget (the fixed EA the
 * fault-forms access through [bx] = scratch+CENTER), so ~half the cases fault
 * (#GP) and ~half resolve — both legs must agree byte-for-byte. */
static int      g_fault_mode;
static unsigned g_ftarget;

/* Paging #PF sub-case state (increment ⑤) — CPL0 paging over a DEDICATED test
 * page (its own 4 KB) whose PTE flags are swept per case (mirrors tcpupf).  The
 * mem-operand access lands in that page; a not-present / RO-under-WP PTE raises
 * #PF whose error code (P/RW; US=0 supervisor at CPL0 — the US=1 leg is the
 * separate CPL3 harness's job) + CR2 are captured by a custom vec-14 handler.
 * Base + increments ①-④ run with paging OFF (this only turns PG on for the pf_
 * phase and off after), so their byte-identical baseline is untouched. */
static unsigned char  g_pdblock[8192];     /* over-alloc → a 4 KB-aligned PD window */
static unsigned char  g_ptblock[8192];     /* over-alloc → a 4 KB-aligned PT window */
static unsigned char  g_testblock[8192];   /* over-alloc → a 4 KB-aligned test page */
static unsigned long  g_pd_lin, g_pt_lin, g_test_lin;
static unsigned short g_test_off, g_test_idx;
static unsigned char *g_pt;                /* aligned PT host pointer (per-case PTE) */
static unsigned char  g_pgon[40], g_pgoff[16];   /* enable(PG+WP)/disable paging SMC */
static unsigned char  g_pfhandler[64];     /* custom vec-14 #PF handler (err+CR2)     */
static unsigned char  g_pftpl[64];         /* runtime-built pf_ templates (test_off)  */
static unsigned short g_pferr;             /* #PF error code (P/RW/US/...)            */
static unsigned long  g_cr2;               /* faulting linear address                */
static unsigned       g_sweep;             /* run mode (set in main before builders)  */

/* Page-span sub-case state (increment ⑦) — a word/dword mem-operand access that
 * STRADDLES a 4 KB boundary, driving lmem_get/lmem_put's PG_FALLBACK ->
 * lin_read_split/lin_write_split per-byte path (distinct from tcpuspan.c, which
 * spans a far-POINTER load).  TWO adjacent LINEAR pages: g_span_lo (identity, so
 * its bytes live in g_spanblock) always present+RW+A+D, and g_span_hi whose PTE
 * is REMAPPED to a NON-ADJACENT physical frame (g_altblock) so a (buggy)
 * contiguous-physical read yields different bytes than the correct per-page
 * split (tcpuspan's lesson: identity mapping makes split-vs-contiguous
 * indistinguishable).  The lo page stays 0x63 so the write-probe's A+D set on
 * the first page (mmu.c xlate_data sets A/D before the SECOND page faults) is a
 * no-op — no fault-probe A/D churn.  The hi page's PTE flags are swept per case
 * (set_span_pte, same g_pte_flags table): not-present -> #PF on read AND write
 * (CR2 = the first byte IN the bad page = the boundary, NOT the access start);
 * present-RO -> #PF on WRITE under WP; present-RW -> resolve + page-2 A/D
 * writeback.  Reuses ⑤'s PG-on window + vec-14 handler; layers after ⑥. */
static unsigned char  g_spanblock[3 * 4096];   /* two adjacent aligned pages (lo + hi) */
static unsigned char  g_altblock[8192];        /* NON-adjacent phys frame for the hi page */
static unsigned long  g_span_lo_lin, g_span_hi_lin, g_span_alt_lin;
static unsigned short g_span_lo_idx, g_span_hi_idx;
static unsigned char *g_span_lo_host, *g_span_alt_host;  /* host views of lo page / alt frame */
static unsigned char  g_sptpl[64];         /* runtime-built sp_ templates (straddle offs) */
static unsigned char  g_roatpl[64];        /* runtime-built roa_ templates (increment ⑧) */

/* ---- self-modifying executor prologue/epilogue -------------------------- */
static unsigned char g_pro[64];   static int g_pro_len;
static unsigned char g_epi[64];   static int g_epi_len;
static unsigned char g_epi_light[64];  static int g_epi_light_len;

static void emit(unsigned char *b, int *n, unsigned char v) { b[(*n)++] = v; }
static void emit_off(unsigned char *b, int *n, void *p)
{
    unsigned off = (unsigned)p;
    emit(b, n, (unsigned char)(off & 0xFF));
    emit(b, n, (unsigned char)(off >> 8));
}
static void emit_imm16(unsigned char *b, int *n, unsigned v)
{
    emit(b, n, (unsigned char)(v & 0xFF));
    emit(b, n, (unsigned char)(v >> 8));
}

static int build_epi(unsigned char *b, int with_flags)
{
    int n = 0;
    if (with_flags) emit(b, &n, 0x9C);                                 /* pushf */
    emit(b, &n, 0x66); emit(b, &n, 0xA3); emit_off(b, &n, &g_out.eax); /* mov [..],eax */
    emit(b, &n, 0x66); emit(b, &n, 0x89); emit(b, &n, 0x0E); emit_off(b, &n, &g_out.ecx);
    emit(b, &n, 0x66); emit(b, &n, 0x89); emit(b, &n, 0x16); emit_off(b, &n, &g_out.edx);
    if (with_flags) { emit(b, &n, 0x8F); emit(b, &n, 0x06); emit_off(b, &n, &g_out.flags); }  /* pop [flags] */
    emit(b, &n, 0x5F); emit(b, &n, 0x5E); emit(b, &n, 0x5D);           /* pop di/si/bp */
    emit(b, &n, 0xC3);                                                 /* ret */
    return n;
}

static void build_engine(void)
{
    unsigned base = (unsigned)(void *)g_scratch + SCR_CENTER;
    int n = 0;
    emit(g_pro, &n, 0x55); emit(g_pro, &n, 0x56); emit(g_pro, &n, 0x57); /* push bp/si/di */
    emit(g_pro, &n, 0xBB); emit_imm16(g_pro, &n, base);                  /* mov bx, scratch+C */
    emit(g_pro, &n, 0xBD); emit_imm16(g_pro, &n, base);                  /* mov bp, scratch+C */
    emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x36); emit_off(g_pro, &n, &g_in.si); /* mov si,[si] */
    emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x3E); emit_off(g_pro, &n, &g_in.di); /* mov di,[di] */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0xA1); emit_off(g_pro, &n, &g_in.eax); /* mov eax,[..] */
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x0E); emit_off(g_pro, &n, &g_in.ecx);
    emit(g_pro, &n, 0x66); emit(g_pro, &n, 0x8B); emit(g_pro, &n, 0x16); emit_off(g_pro, &n, &g_in.edx);
    emit(g_pro, &n, 0xFF); emit(g_pro, &n, 0x36); emit_off(g_pro, &n, &g_in.flags); /* push [flags] */
    emit(g_pro, &n, 0x9D);                                              /* popf */
    g_pro_len = n;

    g_epi_len       = build_epi(g_epi,       1);    /* checksum: capture flags */
    g_epi_light_len = build_epi(g_epi_light, 0);    /* diff sweep: flags in RFLAGS */
}

/* ---- per-instruction test seeding (ported from tcpumem.c) --------------- */
#define NPRNG       20000
#define NPRNG_SWEEP LIGHT_N

static void set_flags_random(void)
{
    g_in.flags = (unsigned short)((prng16() & (F_DEFINED | 0x0400u)) | 0x0002u);
}
static void seed_scratch_val(unsigned short v)
{
    unsigned long d = ((unsigned long)v << 16) | v;
    int i;
    for (i = WIN_LO; i < WIN_HI; i += 4)
        *(unsigned long *)(g_scratch + i) = d;
}
static void seed_scratch_rand(void)
{
    int i;
    for (i = WIN_LO; i < WIN_HI; i += 4)
        *(unsigned long *)(g_scratch + i) =
            ((unsigned long)rand_operand() << 16) | rand_operand();
}
static unsigned long rand32(void)
{ return ((unsigned long)rand_operand() << 16) | rand_operand(); }

/* Descriptor-fault seeding (increment ①): re-arm SEL_TIGHT's byte-granular limit
 * to g_ftarget ± a small jitter, so across the case stream the fault-form access
 * (offset g_ftarget) lands just inside (resolve) or just past (limit #GP) the
 * segment end.  Byte/word/dword forms probe offset+size-1 vs limit.  Uses the
 * main g_rng stream (prng16) — a distinct draw from the register seeding, replayed
 * identically by both legs.  set_desc/base match data16; only the limit moves. */
static void set_tight_limit(void)
{
    long lim = (long)g_ftarget + ((long)(prng16() & 7) - 4);
    if (lim < 0) lim = 0;
    set_desc(&g_gdt[SEL_TIGHT], g_linbase, (unsigned long)lim, 0x92, 0x00);
}
/* Expand-down (increment ③): sweep SEL_ED's limit around g_ftarget.  For expand-
 * down the limit is a LOWER bound — a byte access at off faults iff off <= limit —
 * so this jitter produces the INVERSE fault pattern of set_tight_limit. */
static void set_ed_limit(void)
{
    long lim = (long)g_ftarget + ((long)(prng16() & 7) - 4);
    if (lim < 0) lim = 0;
    set_desc(&g_gdt[SEL_ED], g_linbase, (unsigned long)lim, 0x96, 0x00);
}
/* SS-relative #SS (increment ④): sweep SEL_STK's (expand-down, lower-bound) limit
 * around g_ftarget exactly like set_ed_limit — same INVERSE fault pattern (a low
 * [bp] offset at/below the limit faults) — but on the descriptor loaded into SS,
 * so the seg-limit check runs with seg_idx == SS and the fault is #SS(12). */
static void set_stk_limit(void)
{
    long lim = (long)g_ftarget + ((long)(prng16() & 7) - 4);
    if (lim < 0) lim = 0;
    set_desc(&g_gdt[SEL_STK], g_linbase, (unsigned long)lim, 0x96, 0x00);
}
/* Paging #PF (increment ⑤): re-arm the test-page PTE with a swept flag byte so
 * the case stream hits both the fault leg (not-present P=0 / RO-write under WP)
 * and the resolve leg (present, RW).  Representative P/RW/US/A/D combos (US bits
 * present but inert at CPL0 — supervisor sees user pages too).  Draws from the
 * main prng stream, replayed identically by both legs.  Resets the #PF capture
 * so a resolve case folds clean zeros (the engine only clears g_fault_vec). */
static const unsigned char g_pte_flags[8] = {
    0x00,  /* not present              → #PF(P=0)            */
    0x01,  /* present, RO, supervisor  → read ok / write #PF(P=1,RW) under WP */
    0x03,  /* present, RW, supervisor  → ok                  */
    0x05,  /* present, RO, user        → read ok (CPL0)      */
    0x07,  /* present, RW, user        → ok                  */
    0x21,  /* present, RO, accessed    → A already set       */
    0x63,  /* present, RW, accessed+dirty                    */
    0xFF,  /* every flag bit set                             */
};
static void set_test_pte(void)
{
    unsigned f = g_pte_flags[prng16() & 7];
    w32(&g_pt[(unsigned)g_test_idx * 4], (g_test_lin & ~0xFFFul) | (unsigned long)f);
    g_pferr = 0; g_cr2 = 0;
}

/* A/D writeback (increment ⑥): arm the test-page PTE PRESENT + RW (so every
 * access RESOLVES — no #PF) but sweep the INITIAL Accessed/Dirty bits, so the
 * page walk must set A on a read and A+D on a write and write the changed PTE
 * back to guest RAM.  fold_out folds the resulting PTE for these cases, so the
 * cksum leg now COMPARES the A/D writeback that ⑤ only exercised in the sweep
 * (whose full-RAM snapshot already diffs it).  Combos cover the 0->1 transition,
 * the idempotent already-set skip (`if (!(pte & A))`), and A-set-while-D-preset.
 * The US bit is varied but inert at CPL0 (A/D maintenance is US-independent). */
static const unsigned char g_ad_flags[8] = {
    0x03,  /* P,RW,     A=0 D=0  -> read sets A(0x23), write sets A+D(0x63) */
    0x07,  /* P,RW,US,  A=0 D=0                                            */
    0x23,  /* P,RW,     A=1 D=0  -> read no-op, write sets D(0x63)         */
    0x27,  /* P,RW,US,  A=1 D=0                                            */
    0x43,  /* P,RW,     A=0 D=1  -> any access sets A(0x63)                */
    0x47,  /* P,RW,US,  A=0 D=1                                            */
    0x63,  /* P,RW,     A=1 D=1  -> no writeback                           */
    0x67,  /* P,RW,US,  A=1 D=1                                            */
};
static void set_ad_pte(void)
{
    unsigned f = g_ad_flags[prng16() & 7];
    w32(&g_pt[(unsigned)g_test_idx * 4], (g_test_lin & ~0xFFFul) | (unsigned long)f);
    g_pferr = 0; g_cr2 = 0;
}

/* ---- increment ⑧: does a FAULTING access set Accessed? (RO page, CPL0+WP) ---- *
 * ★이 축은 여기서만 묻는다.  증분 ②/⑤ 의 RO-write 폼은 err+CR2 만 접고 PTE 를
 * «안 접는다» — 그래서 「폴트한 접근이 A 를 세우는가」는 이 증분이 없으면 체크섬에
 * 안 실린다.  우리 xlate_data 는 권한 검사를 tlb_touch_ad 보다 «먼저» 하므로
 * 폴트하면 A 를 안 세우고, RMW(`add [ro],al`)는 «읽기가 먼저 통과하며 A 를 세운 뒤»
 * 쓰기가 폴트한다.  RMW 를 쓰기 의도 한 번으로 합치면 이 A 관측이 바뀌므로, 합쳐도
 * 되는지는 실리콘의 답이 정한다.  골든 레그가 VM(=실리콘)이므로 실리콘이 답한다.
 *
 * PTE 를 present + RW=0 으로 두고 A(와 US)를 스윕한다.  폼 셋:
 *   roa_r   `mov al,[o]`   — RO 페이지 읽기: 폴트 없음, A 를 세운다 (대조군)
 *   roa_w   `mov [o],al`   — 순수 쓰기: #PF.  ★폴트한 쓰기가 A 를 세우나?
 *   roa_rmw `add [o],al`   — RMW: 우리는 읽기가 A 를 세운 뒤 쓰기가 폴트한다
 *   roa_rmww `add [o],ax`  — 같은 것의 word 폭
 * fold 는 err+CR2 «와 접근 후 PTE» 를 접는다 — A 비트가 그래야 비교된다. */
static const unsigned char g_roa_flags[4] = {
    0x01,  /* P, RW=0,     A=0 */
    0x05,  /* P, RW=0, US, A=0 */
    0x21,  /* P, RW=0,     A=1  — 이미 서 있으면 양 축이 같아야 한다(멱등 대조) */
    0x25,  /* P, RW=0, US, A=1 */
};

/* Page-span (increment ⑦): re-arm the HI (2nd) page's PTE to the NON-adjacent alt
 * frame with a swept flag byte (reuse ⑤'s g_pte_flags — presence/RW/type), so the
 * straddling access hits both the fault leg (2nd page not-present -> #PF read+write,
 * or present-RO -> #PF write under WP) and the resolve leg (present+RW -> the split
 * moves the bytes across the boundary and promotes the 2nd page's A/D).  The lo
 * page keeps its identity 0x63 (untouched here).  Reset the boundary window to a
 * fixed pattern with DISTINCT bytes each case: it makes byte-routing observable in
 * the loaded register (a contiguous read would grab the wrong second-page bytes)
 * and pins "untouched" for the fault legs (fault-order fidelity: lin_write_split
 * probes every byte before committing, so a 2nd-page fault leaves lo untouched). */
static void set_span_pte(void)
{
    unsigned f = g_pte_flags[prng16() & 7];
    w32(&g_pt[(unsigned)g_span_hi_idx * 4], (g_span_alt_lin & ~0xFFFul) | (unsigned long)f);
    w32(g_span_lo_host  + 0xFFC, 0x44332211UL);   /* lo  bytes @0xFFC..0xFFF = 11 22 33 44 */
    w32(g_span_alt_host + 0,     0x88776655UL);   /* alt bytes @0..3         = 55 66 77 88 */
    g_pferr = 0; g_cr2 = 0;
}

static const test_t g_tests[];
static const test_t *g_cur_test;

/* ★A 비트를 «관측» 으로 만들기 위해 폼이 초기 A 를 고른다: 태그가 'A' 로 끝나면
 * A=1 로만(세울 것이 없다 → 양 축이 같아야 한다), 아니면 A=0 으로만. */
static void set_roa_pte(void)
{
    unsigned f;
    const char *t = g_cur_test ? g_cur_test->tag : "";
    int n = 0; while (t[n]) n++;
    if (n && t[n-1] == 'A') f = (prng16() & 1) ? 0x25u : 0x21u;   /* A=1 */
    else                    f = (prng16() & 1) ? 0x05u : 0x01u;   /* A=0 */
    (void)g_roa_flags;
    w32(&g_pt[(unsigned)g_test_idx * 4], (g_test_lin & ~0xFFFul) | (unsigned long)f);
    g_pferr = 0; g_cr2 = 0;
}

static int streq(const char *a, const char *b)
{ while (*a && *a == *b) { a++; b++; } return *a == *b; }

static void fix_form_seed(void)
{
    unsigned anchor = (unsigned)(void *)g_scratch + SCR_CENTER;
    long j = (long)(prng16() & (2 * IDX_BOUND - 1)) - IDX_BOUND;
    if      (streq(g_cur_test->tag, "add_sibase")) g_in.si = (unsigned short)((long)anchor + j);
    else if (streq(g_cur_test->tag, "add_dibase")) g_in.di = (unsigned short)((long)anchor + j);
    else if (g_cur_test->tag[0] == 'b' && g_cur_test->tag[1] == 't')
        g_in.ecx = (unsigned long)(long)(short)((prng16() & 0xBF) - 64);
}

static void set_inputs_cross(int i, int j)
{
    unsigned long v = ((unsigned long)g_bound[i] << 16) | g_bound[i];
    g_in.eax = g_in.ecx = g_in.edx = v;
    g_in.si = prng16() & (IDX_BOUND - 1);
    g_in.di = prng16() & (IDX_BOUND - 1);
    fix_form_seed();
    seed_scratch_val(g_bound[j]);
    set_flags_random();
    if (g_fault_mode == 1) set_tight_limit();
    else if (g_fault_mode == 2) set_ed_limit();
    else if (g_fault_mode == 3) set_stk_limit();
    else if (g_fault_mode == 4) set_test_pte();
    else if (g_fault_mode == 5) set_ad_pte();
    else if (g_fault_mode == 6) set_span_pte();
    else if (g_fault_mode == 7) set_roa_pte();
}
static void seed_random(void)
{
    g_in.eax = rand32(); g_in.ecx = rand32(); g_in.edx = rand32();
    g_in.si = prng16() & (IDX_BOUND - 1);
    g_in.di = prng16() & (IDX_BOUND - 1);
    fix_form_seed();
    seed_scratch_rand();
    set_flags_random();
    if (g_fault_mode == 1) set_tight_limit();
    else if (g_fault_mode == 2) set_ed_limit();
    else if (g_fault_mode == 3) set_stk_limit();
    else if (g_fault_mode == 4) set_test_pte();
    else if (g_fault_mode == 5) set_ad_pte();
    else if (g_fault_mode == 6) set_span_pte();
    else if (g_fault_mode == 7) set_roa_pte();
}

#define NSPECIAL       (NBOUND * NBOUND)
#define NSPECIAL_SWEEP 0
static void seed_special(int r) { set_inputs_cross(r / NBOUND, r % NBOUND); }

static unsigned long fold_out(unsigned long h, const test_t *t)
{
    int i;
    h = fold(h, g_out.eax); h = fold(h, g_out.ecx); h = fold(h, g_out.edx);
    h = fold(h, (unsigned long)(g_out.flags & F_DEFINED & ~t->undef));
    h = fold(h, (unsigned long)g_fault_vec);
    if (g_fault_mode == 4) {                       /* paging #PF: fold error code + CR2 */
        h = fold(h, (unsigned long)g_pferr);
        h = fold(h, g_cr2);
    } else if (g_fault_mode == 5) {                /* A/D writeback: fold the post-access PTE */
        h = fold(h, *(unsigned long *)(g_pt + (unsigned)g_test_idx * 4));
    } else if (g_fault_mode == 6) {                /* page-span: err+CR2 + both PTEs + boundary bytes */
        h = fold(h, (unsigned long)g_pferr);
        h = fold(h, g_cr2);
        h = fold(h, *(unsigned long *)(g_pt + (unsigned)g_span_lo_idx * 4));
        h = fold(h, *(unsigned long *)(g_pt + (unsigned)g_span_hi_idx * 4));
        h = fold(h, *(unsigned long *)(g_span_lo_host  + 0xFFC));  /* lo page last dword  */
        h = fold(h, *(unsigned long *)(g_span_alt_host + 0));      /* alt frame first dword */
    } else if (g_fault_mode == 7) {                /* ⑧ RO 페이지: err+CR2 «와» 접근 후 PTE */
        h = fold(h, (unsigned long)g_pferr);
        h = fold(h, g_cr2);
        h = fold(h, *(unsigned long *)(g_pt + (unsigned)g_test_idx * 4));
    }
    for (i = WIN_LO; i < WIN_HI; i += 4) h = fold(h, *(unsigned long *)(g_scratch + i));
    return h;
}

/* ---- instruction catalog + shared engine (case-gen only, no main) ------- */
#include "testcpu_table_memp.inc"   /* ★손 폼만 — 유도 폼(d_*)까지 얹으면 DGROUP 64 K 초과 (Makefile 참조) */

#define RND_MEMOFF_VALUE() ((long)((imm_prng16() & (2 * IDX_BOUND - 1)) - IDX_BOUND))
#define RND_ABS16_VALUE() ((long)((unsigned)(void *)g_scratch + SCR_CENTER) \
                           + (long)(imm_prng16() & (2 * IDX_BOUND - 1)) - IDX_BOUND)
#define TESTCPU_ENGINE_NO_MAIN         /* PM harness provides its own main + run_suite */
#include "testcpu_engine.h"   /* run_one / run_test / run_test_sweep / BUILD_CODEBUF */

/* ---- descriptor-limit #GP fault-forms (axis-1 increment ①) -------------- *
 * A small catalog of ES-relative [bx] accesses (read/write, byte/word/dword) run
 * through SEL_TIGHT.  BX is the base prologue's fixed scratch+CENTER pointer, so
 * the access offset is constant (= g_ftarget) and the per-case swept limit alone
 * decides fault vs resolve.  The dword form probes the offset+size-1 boundary
 * hardest.  rnd_sz=0: no imm/disp to patch.  Same fold as the base forms — the
 * captured g_fault_vec (0xFF resolve / 13 = #GP) is what the two legs must match.
 *
 * Each form's TEMPLATE begins with `push SEL_TIGHT; pop es` (68 18 00 07); the ES
 * load lives in the template, NOT the prologue, so the fault-forms reuse the base
 * 36-byte prologue and keep the codebuf layout FIXED across the base->gpl form
 * transition.  (This started as a workaround: appending the ES load to the
 * prologue instead shifted the template +4 bytes, and the FIRST replayed case
 * after that shift mis-executed.  Root-caused later to the markverify HV-replay,
 * not this harness: its END-marker path broke the replay leaving a KVM deferred-IO
 * completion pending, which the NEXT case's KVM_RUN ran against the fresh baseline
 * rip — advancing it +2 only when the shift made that baseline coincide with the
 * prior form's marker-OUT address.  Fixed in kvm/markverify via flush_pending_io,
 * so the layout no longer MUST stay fixed — but keeping the ES load in the
 * template is a fine, self-contained placement, so it stays.)  The 0x26 ES-
 * override narrows ES (not DS), so DS stays flat for the fault handler's captures
 * (see the SEL_TIGHT note above).  Loading ES each case re-reads GDT[SEL_TIGHT],
 * picking up the limit set_tight_limit just swept. */
static const unsigned char FTPL[] = {
    0x68,0x18,0x00,0x07, 0x26,0x8A,0x07,        /* gpl_rb  push 0x18;pop es; mov al,es:[bx]  */
    0x68,0x18,0x00,0x07, 0x26,0x88,0x07,        /* gpl_wb  ...; mov es:[bx],al               */
    0x68,0x18,0x00,0x07, 0x26,0x8B,0x07,        /* gpl_rw  ...; mov ax,es:[bx]                */
    0x68,0x18,0x00,0x07, 0x26,0x89,0x07,        /* gpl_ww  ...; mov es:[bx],ax                */
    0x68,0x18,0x00,0x07, 0x26,0x66,0x8B,0x07,   /* gpl_rd  ...; mov eax,es:[bx]               */
};
static const test_t g_ftests[] = {
    { "gpl_rb", FTPL + 0,  7, 0, 0, 0, RND_VALUE },
    { "gpl_wb", FTPL + 7,  7, 0, 0, 0, RND_VALUE },
    { "gpl_rw", FTPL + 14, 7, 0, 0, 0, RND_VALUE },
    { "gpl_ww", FTPL + 21, 7, 0, 0, 0, RND_VALUE },
    { "gpl_rd", FTPL + 28, 8, 0, 0, 0, RND_VALUE },
};
#define NFTESTS (int)(sizeof(g_ftests) / sizeof(g_ftests[0]))

/* ---- read-only-write #GP fault-forms (axis-1 increment ②) --------------- *
 * Each loads ES := SEL_RO (a flat read-only data descriptor) via the template,
 * then accesses scratch through it.  READS resolve (RO permits reads); WRITES
 * raise #GP(0) (store to a non-writable segment).  No per-case sweep — the type
 * is fixed, so the read/write direction alone decides fault vs resolve, and the
 * two legs must agree on both.  Same fold + capture as the gpl forms. */
static const unsigned char RTPL[] = {
    0x68,0x20,0x00,0x07, 0x26,0x8A,0x07,        /* ro_rb  push SEL_RO;pop es; mov al,es:[bx]  (read OK)   */
    0x68,0x20,0x00,0x07, 0x26,0x88,0x07,        /* ro_wb  ...; mov es:[bx],al   (write -> #GP)            */
    0x68,0x20,0x00,0x07, 0x26,0x8B,0x07,        /* ro_rw  ...; mov ax,es:[bx]   (read OK)                 */
    0x68,0x20,0x00,0x07, 0x26,0x89,0x07,        /* ro_ww  ...; mov es:[bx],ax   (write -> #GP)            */
    0x68,0x20,0x00,0x07, 0x26,0x66,0x89,0x07,   /* ro_wd  ...; mov es:[bx],eax  (write -> #GP)            */
};
static const test_t g_rtests[] = {
    { "ro_rb", RTPL + 0,  7, 0, 0, 0, RND_VALUE },
    { "ro_wb", RTPL + 7,  7, 0, 0, 0, RND_VALUE },
    { "ro_rw", RTPL + 14, 7, 0, 0, 0, RND_VALUE },
    { "ro_ww", RTPL + 21, 7, 0, 0, 0, RND_VALUE },
    { "ro_wd", RTPL + 28, 8, 0, 0, 0, RND_VALUE },
};
#define NRTESTS (int)(sizeof(g_rtests) / sizeof(g_rtests[0]))

/* ---- expand-down limit #GP fault-forms (axis-1 increment ③) ------------- *
 * Each loads ES := SEL_ED (an expand-down writable data descriptor whose limit is
 * swept per case by set_ed_limit) then accesses scratch+CENTER through it.  For an
 * expand-down segment the limit is a LOWER bound: the access RESOLVES when its
 * offset is above the swept limit and FAULTS (#GP(0)) when at or below it — the
 * INVERSE of the gpl (expand-up) forms.  Read + write mix (SEL_ED is writable, so
 * writes exercise the limit bound, not the write-permission check). */
static const unsigned char EDPL[] = {
    0x68,0x28,0x00,0x07, 0x26,0x8A,0x07,        /* ed_rb  push SEL_ED;pop es; mov al,es:[bx]  */
    0x68,0x28,0x00,0x07, 0x26,0x88,0x07,        /* ed_wb  ...; mov es:[bx],al                 */
    0x68,0x28,0x00,0x07, 0x26,0x8B,0x07,        /* ed_rw  ...; mov ax,es:[bx]                 */
    0x68,0x28,0x00,0x07, 0x26,0x89,0x07,        /* ed_ww  ...; mov es:[bx],ax                 */
    0x68,0x28,0x00,0x07, 0x26,0x66,0x8B,0x07,   /* ed_rd  ...; mov eax,es:[bx]                */
};
static const test_t g_etests[] = {
    { "ed_rb", EDPL + 0,  7, 0, 0, 0, RND_VALUE },
    { "ed_wb", EDPL + 7,  7, 0, 0, 0, RND_VALUE },
    { "ed_rw", EDPL + 14, 7, 0, 0, 0, RND_VALUE },
    { "ed_ww", EDPL + 21, 7, 0, 0, 0, RND_VALUE },
    { "ed_rd", EDPL + 28, 8, 0, 0, 0, RND_VALUE },
};
#define NETESTS (int)(sizeof(g_etests) / sizeof(g_etests[0]))

/* ---- SS-relative #SS fault-forms (axis-1 increment ④) ------------------- *
 * Each loads SS := SEL_STK (an expand-down writable data descriptor whose limit
 * is swept per case by set_stk_limit) via `push SEL_STK; pop ss` (68 30 00 17),
 * then accesses scratch+CENTER through a BP-relative operand ([bp], whose DEFAULT
 * segment is SS — NO override, unlike the gpl/ro/ed forms' 0x26 ES-override).
 * That makes the logical->linear check run with seg_idx == SS: an offset at/below
 * the (expand-down lower-bound) limit RESOLVES above it and FAULTS #SS(12) at or
 * below it — the same inverse pattern as ed_ but through SS, so it exercises
 * seg_limit_vec's (seg_idx==SS)?12:13 branch (the whole point of this increment).
 * Read + write mix (SEL_STK is writable, so writes exercise the limit bound, not
 * the write-permission check).  Expand-down keeps SP in the high valid region so
 * every stack push (prologue/epilogue AND the CPU's #SS fault frame) stays in
 * range — see the SEL_STK note above.  `pop ss` is 0x17 (cf. `pop es` = 0x07). */
static const unsigned char STPL[] = {
    0x68,0x30,0x00,0x17, 0x8A,0x46,0x00,        /* stk_rb  push SEL_STK;pop ss; mov al,[bp]  */
    0x68,0x30,0x00,0x17, 0x88,0x46,0x00,        /* stk_wb  ...; mov [bp],al                  */
    0x68,0x30,0x00,0x17, 0x8B,0x46,0x00,        /* stk_rw  ...; mov ax,[bp]                  */
    0x68,0x30,0x00,0x17, 0x89,0x46,0x00,        /* stk_ww  ...; mov [bp],ax                  */
    0x68,0x30,0x00,0x17, 0x66,0x8B,0x46,0x00,   /* stk_rd  ...; mov eax,[bp]                 */
};
static const test_t g_stests[] = {
    { "stk_rb", STPL + 0,  7, 0, 0, 0, RND_VALUE },
    { "stk_wb", STPL + 7,  7, 0, 0, 0, RND_VALUE },
    { "stk_rw", STPL + 14, 7, 0, 0, 0, RND_VALUE },
    { "stk_ww", STPL + 21, 7, 0, 0, 0, RND_VALUE },
    { "stk_rd", STPL + 28, 8, 0, 0, 0, RND_VALUE },
};
#define NSTESTS (int)(sizeof(g_stests) / sizeof(g_stests[0]))

/* ---- paging #PF fault-forms (axis-1 increment ⑤, CPL0) ------------------ *
 * Each form flushes the test page's TLB entry (invlpg [test_off], since the PTE
 * was just re-armed by set_test_pte) then accesses the test page through a
 * DS-relative direct offset ([test_off]).  A not-present PTE (P=0) faults #PF on
 * both reads and writes; a present-but-RO PTE faults only on WRITE (P=1,RW=1)
 * because pm_build_pg enables CR0.WP, so a supervisor store to a read-only page
 * faults.  The custom vec-14 handler records g_fault_vec=14 + the error code +
 * CR2; fold_out folds err+CR2 for these forms.  test_off is a RUNTIME value, so
 * the templates are built by build_pf_forms into g_pftpl (the .tmpl pointers
 * below are the compile-time-constant slot addresses).  rnd_sz=0: no imm/disp
 * patch (the disp16 is the baked test offset, not random). */
static void build_pf_forms(void)
{
    unsigned char *b = g_pftpl; int n = 0; unsigned o = g_test_off;
#define PF_INVLPG() do { b[n++]=0x0F; b[n++]=0x01; b[n++]=0x3E; w16(&b[n],o); n+=2; } while (0)
    PF_INVLPG(); b[n++]=0xA0; w16(&b[n],o); n+=2;               /* pf_rb  mov al,[o]   @0  (8) */
    PF_INVLPG(); b[n++]=0xA2; w16(&b[n],o); n+=2;               /* pf_wb  mov [o],al   @8  (8) */
    PF_INVLPG(); b[n++]=0xA1; w16(&b[n],o); n+=2;               /* pf_rw  mov ax,[o]   @16 (8) */
    PF_INVLPG(); b[n++]=0xA3; w16(&b[n],o); n+=2;               /* pf_ww  mov [o],ax   @24 (8) */
    PF_INVLPG(); b[n++]=0x66; b[n++]=0xA1; w16(&b[n],o); n+=2;  /* pf_rd  mov eax,[o]  @32 (9) */
#undef PF_INVLPG
}
static const test_t g_pftests[] = {
    { "pf_rb", g_pftpl + 0,  8, 0, 0, 0, RND_VALUE },
    { "pf_wb", g_pftpl + 8,  8, 0, 0, 0, RND_VALUE },
    { "pf_rw", g_pftpl + 16, 8, 0, 0, 0, RND_VALUE },
    { "pf_ww", g_pftpl + 24, 8, 0, 0, 0, RND_VALUE },
    { "pf_rd", g_pftpl + 32, 9, 0, 0, 0, RND_VALUE },
};
#define NPFTESTS (int)(sizeof(g_pftests) / sizeof(g_pftests[0]))

/* ---- A/D writeback forms (axis-1 increment ⑥, CPL0) --------------------- *
 * REUSE the pf_ templates (g_pftpl: `invlpg [test_off]; access [test_off]`) —
 * the instruction bytes are identical to ⑤; only the PHASE differs.  Under mode
 * 5, set_ad_pte arms the PTE present+RW with a swept initial A/D, so each access
 * RESOLVES (no #PF) and the page walk writes A (reads) or A+D (writes) back to
 * the PTE.  The invlpg before each access forces a full re-walk (TLB miss), so
 * this exercises the xlate_data success-path writeback; fold_out folds the
 * resulting PTE, so the two legs must agree on the exact A/D bits written back.
 * (The read forms set only A; the write forms set A+D — the mix covers both.) */
static const test_t g_adtests[] = {
    { "ad_rb", g_pftpl + 0,  8, 0, 0, 0, RND_VALUE },   /* read  -> A   */
    { "ad_wb", g_pftpl + 8,  8, 0, 0, 0, RND_VALUE },   /* write -> A+D */
    { "ad_rw", g_pftpl + 16, 8, 0, 0, 0, RND_VALUE },   /* read  -> A   */
    { "ad_ww", g_pftpl + 24, 8, 0, 0, 0, RND_VALUE },   /* write -> A+D */
    { "ad_rd", g_pftpl + 32, 9, 0, 0, 0, RND_VALUE },   /* read  -> A   */
};
#define NADTESTS (int)(sizeof(g_adtests) / sizeof(g_adtests[0]))

/* ---- page-span mem-operand fault-forms (axis-1 increment ⑦, CPL0) ------- *
 * Each form flushes the HI (2nd) page's TLB entry (invlpg — its PTE was just
 * re-armed by set_span_pte) then reads/writes through a DS-relative direct
 * offset positioned so the access STRADDLES the lo/hi page boundary: a WORD at
 * boundary-1 (byte b-1 in lo, byte b in hi) and a DWORD at boundary-2 (bytes
 * b-2,b-1 in lo, bytes b,b+1 in hi).  Byte forms are absent — a single byte can
 * never span.  This drives lmem_get/lmem_put's PG_FALLBACK -> lin_read/write_split
 * per-byte path.  On a not-present / RO(write-under-WP) 2nd page the split's
 * per-byte xlate_data faults #PF with CR2 = the FIRST byte in the hi page (the
 * boundary, not the access start); on a present+RW 2nd page the bytes move
 * across the boundary and the walk promotes the hi page's A/D.  test_off is a
 * RUNTIME value, so the templates are baked by build_span_forms into g_sptpl;
 * the custom vec-14 handler + fold (mode 6) capture err+CR2 + both PTEs + the
 * boundary bytes.  rnd_sz=0: the disp16 is the baked straddle offset, not random. */
static void build_span_forms(void)
{
    unsigned char *b = g_sptpl; int n = 0;
    unsigned hp = (unsigned)(g_span_hi_lin - g_linbase);   /* hi page offset (invlpg + boundary) */
    unsigned wo = hp - 1;                                  /* word straddle:  [b-1]|[b]      */
    unsigned dw = hp - 2;                                  /* dword straddle: [b-2,b-1]|[b,b+1] */
#define SP_INVLPG() do { b[n++]=0x0F; b[n++]=0x01; b[n++]=0x3E; w16(&b[n],hp); n+=2; } while (0)
    SP_INVLPG(); b[n++]=0xA1; w16(&b[n],wo); n+=2;               /* sp_rw  mov ax,[wo]   @0  (8) */
    SP_INVLPG(); b[n++]=0xA3; w16(&b[n],wo); n+=2;               /* sp_ww  mov [wo],ax   @8  (8) */
    SP_INVLPG(); b[n++]=0x66; b[n++]=0xA1; w16(&b[n],dw); n+=2;  /* sp_rd  mov eax,[dw]  @16 (9) */
    SP_INVLPG(); b[n++]=0x66; b[n++]=0xA3; w16(&b[n],dw); n+=2;  /* sp_wd  mov [dw],eax  @25 (9) */
#undef SP_INVLPG
}
static const test_t g_sptests[] = {
    { "sp_rw", g_sptpl + 0,  8, 0, 0, 0, RND_VALUE },   /* word  read  across boundary       */
    { "sp_ww", g_sptpl + 8,  8, 0, 0, 0, RND_VALUE },   /* word  write across boundary       */
    { "sp_rd", g_sptpl + 16, 9, 0, 0, 0, RND_VALUE },   /* dword read  across boundary (9 B) */
    { "sp_wd", g_sptpl + 25, 9, 0, 0, 0, RND_VALUE },   /* dword write across boundary (@25: sp_rd is 9 B, not 8) */
};
#define NSPTESTS (int)(sizeof(g_sptests) / sizeof(g_sptests[0]))

/* ---- increment ⑧ templates: RO 페이지 접근 (invlpg 로 매번 재-walk 강제) ------ */
static void build_roa_forms(void)
{
    unsigned char *b = g_roatpl; int n = 0; unsigned o = g_test_off;
#define ROA_INVLPG() do { b[n++]=0x0F; b[n++]=0x01; b[n++]=0x3E; w16(&b[n],o); n+=2; } while (0)
    ROA_INVLPG(); b[n++]=0xA0; w16(&b[n],o); n+=2;                   /* roa_r    mov al,[o]  @0  (8) */
    ROA_INVLPG(); b[n++]=0xA2; w16(&b[n],o); n+=2;                   /* roa_w    mov [o],al  @8  (8) */
    ROA_INVLPG(); b[n++]=0x00; b[n++]=0x06; w16(&b[n],o); n+=2;      /* roa_rmw  add [o],al  @16 (9) */
    ROA_INVLPG(); b[n++]=0x01; b[n++]=0x06; w16(&b[n],o); n+=2;      /* roa_rmww add [o],ax  @25 (9) */
#undef ROA_INVLPG
}
static const test_t g_roatests[] = {
    { "roa_r",    g_roatpl + 0,  8, 0, 0, 0, RND_VALUE },   /* 폴트 없음 — A 를 세운다(대조군) */
    { "roa_w",    g_roatpl + 8,  8, 0, 0, 0, RND_VALUE },   /* ★폴트한 «쓰기» 가 A 를 세우나 */
    /* ★플래그를 fold 에서 «뺀다»(undef=F_DEFINED).  RMW 가 갈리는 이유 후보가 둘이라
     * (①폴트한 명령이 플래그를 남기나 ②폴트한 접근이 A 를 세우나) 한 번에 하나씩
     * 본다 — 이 판은 ②만 남긴다. */
    { "roa_rmw",  g_roatpl + 16, 9, F_DEFINED, 0, 0, RND_VALUE },
    { "roa_rmww", g_roatpl + 25, 9, F_DEFINED, 0, 0, RND_VALUE },
    /* ★A=1 로 미리 세워 둔 판 — 세울 것이 없으므로 «양 축이 같아야» 한다.
     * 이게 같고 위(A=0)가 다르면 차이의 정체가 A 비트라는 것이 관측된다. */
    { "roa_rmwA",  g_roatpl + 16, 9, F_DEFINED, 0, 0, RND_VALUE },
    { "roa_rmwwA", g_roatpl + 25, 9, F_DEFINED, 0, 0, RND_VALUE },
    /* 플래그를 «남긴» 판 — 위와 짝지어 ①을 가른다 */
    { "roa_rmwF",  g_roatpl + 16, 9, 0, 0, 0, RND_VALUE },
    { "roa_rmwFA", g_roatpl + 16, 9, 0, 0, 0, RND_VALUE },
    { "roa_wA",    g_roatpl + 8,  8, 0, 0, 0, RND_VALUE },
};
#define NROATESTS (int)(sizeof(g_roatests) / sizeof(g_roatests[0]))

/* Custom #PF (vector 14) handler — installed on vec 14 only (build_tables
 * overrides that one IDT gate).  Unlike the byte-vec faultvec handler, it ALSO
 * records the error code (at [bp+4], above the saved bp/ax) and CR2, but it
 * stays engine-compatible: it writes the BYTE g_fault_vec=14 the fold reads and
 * resumes at the engine's g_resume_ip (the per-case epilogue).  #PF pushes an
 * error code, so it pops it (add sp,2) to keep the IRET frame well-formed.
 * (eax is clobbered by `mov eax,cr2`, but the handler is guest code run
 * identically by HV-golden and pure-jit, so the clobber is symmetric.) */
static void build_pf_handler(void)
{
    unsigned char *b = g_pfhandler; int n = 0;
    if (g_sweep) { b[n++]=0xE6; b[n++]=0xE9; }                        /* END marker */
    b[n++]=0x50; b[n++]=0x55; b[n++]=0x89; b[n++]=0xE5;               /* push ax;push bp;mov bp,sp */
    b[n++]=0xC6; b[n++]=0x06; w16(&b[n],(unsigned)&g_fault_vec); n+=2; b[n++]=14; /* mov byte[g_fault_vec],14 */
    b[n++]=0x8B; b[n++]=0x46; b[n++]=0x04;                            /* mov ax,[bp+4] (errcode) */
    b[n++]=0xA3; w16(&b[n],(unsigned)&g_pferr); n+=2;                 /* mov [g_pferr],ax */
    b[n++]=0x0F; b[n++]=0x20; b[n++]=0xD0;                            /* mov eax,cr2 */
    b[n++]=0x66; b[n++]=0xA3; w16(&b[n],(unsigned)&g_cr2); n+=2;      /* mov [g_cr2],eax */
    b[n++]=0xA1; w16(&b[n],(unsigned)&g_resume_ip); n+=2;             /* mov ax,[g_resume_ip] */
    b[n++]=0x89; b[n++]=0x46; b[n++]=0x06;                            /* mov [bp+6],ax (IP above errcode) */
    b[n++]=0x5D; b[n++]=0x58;                                         /* pop bp; pop ax */
    b[n++]=0x83; b[n++]=0xC4; b[n++]=0x02; b[n++]=0xCF;               /* add sp,2; iret */
}

/* ---- PM16 suite driver (near-called from the stub, runs the loops) ------ */
void run_suite(void)
{
    int i;
    /* Paging tables (written now with PG still OFF — inert data until the pf
     * phase turns PG on).  The aligned PD/PT live inside the over-allocated
     * blocks; identity-map the low 4 MB with A+D PRE-SET (0x63) so a walk's A/D
     * writeback never produces a spurious HV-only dirtied-RAM diff (per tcpupf) —
     * every page except the test page, whose PTE set_test_pte overwrites. */
    unsigned char *pd = g_pdblock + ((unsigned)(g_pd_lin - g_linbase) - (unsigned)(void *)g_pdblock);
    g_pt = g_ptblock + ((unsigned)(g_pt_lin - g_linbase) - (unsigned)(void *)g_ptblock);
    for (i = 0; i < 1024; i++) w32(&g_pt[i * 4], ((unsigned long)i << 12) | 0x63);  /* identity, A+D */
    for (i = 0; i < 1024; i++) w32(&pd[i * 4], 0);
    w32(&pd[0], g_pt_lin | 0x23);                              /* PD[0] = PT | present,RW,A */

    g_rng     = 0x12345678UL;   /* fixed seeds: VM and jit run identical streams */
    g_imm_rng = 0x9E3779B9UL;
    g_fault_mode = 0;
    for (i = 0; i < NTESTS; i++) {
        if (g_sweep) {
            /* ★nosweep 폼(x87 env 저장 — HV 재생 레그가 내부 포인터를 못 든다)은 엔진 main 과 같이 건너뛴다 */
            if (g_tests[i].nosweep) { e9s("[testcpu] "); e9s(g_tests[i].tag);
                                      e9s(" sweep-skip=hv-replay-cannot-hold-x87-ptrs\n"); }
            else run_test_sweep(&g_tests[i]);
        }
        else         run_test(&g_tests[i]);
    }
    /* --- axis-1 increment ①: descriptor-limit #GP sub-cases --- */
    g_ftarget    = (unsigned)(void *)g_scratch + SCR_CENTER;   /* [bx] EA offset */
    g_fault_mode = 1;                          /* ES load lives in each template (no prologue shift) */
    for (i = 0; i < NFTESTS; i++) {
        if (g_sweep) run_test_sweep(&g_ftests[i]);
        else         run_test(&g_ftests[i]);
    }
    /* --- axis-1 increment ②: read-only-write #GP sub-cases --- */
    g_fault_mode = 0;                          /* SEL_RO type is fixed — no per-case limit sweep */
    for (i = 0; i < NRTESTS; i++) {
        if (g_sweep) run_test_sweep(&g_rtests[i]);
        else         run_test(&g_rtests[i]);
    }
    /* --- axis-1 increment ③: expand-down limit #GP sub-cases --- */
    g_fault_mode = 2;                          /* sweep SEL_ED's (lower-bound) limit per case */
    for (i = 0; i < NETESTS; i++) {
        if (g_sweep) run_test_sweep(&g_etests[i]);
        else         run_test(&g_etests[i]);
    }
    /* --- axis-1 increment ④: SS-relative #SS sub-cases --- */
    g_fault_mode = 3;                          /* sweep SEL_STK's (expand-down, lower-bound) SS limit per case */
    for (i = 0; i < NSTESTS; i++) {
        if (g_sweep) run_test_sweep(&g_stests[i]);
        else         run_test(&g_stests[i]);
    }
    /* --- axis-1 increment ⑤: paging #PF sub-cases (CPL0, US=0 supervisor) --- *
     * Enable paging (PG+WP) ONLY for this phase — the base + ①-④ forms above ran
     * with PG off, so their baseline is untouched.  set_test_pte sweeps the test
     * page's PTE flags per case; the mem access lands in that page and faults #PF
     * (P=0 not-present, or RW under WP), captured by the vec-14 handler. */
    ((void (*)(void))(void *)g_pgon)();         /* enable paging + WP */
    g_fault_mode = 4;
    for (i = 0; i < NPFTESTS; i++) {
        if (g_sweep) run_test_sweep(&g_pftests[i]);
        else         run_test(&g_pftests[i]);
    }
    /* --- axis-1 increment ⑥: A/D writeback (reuses this PG-on window) --- *
     * The PTE is armed present+RW with a swept initial A/D (set_ad_pte); each
     * access RESOLVES and the walk sets A (read) / A+D (write), written back to
     * guest RAM.  fold_out folds the resulting PTE so the cksum leg compares the
     * writeback (the sweep already diffs it via its full-RAM snapshot). */
    g_fault_mode = 5;
    for (i = 0; i < NADTESTS; i++) {
        if (g_sweep) run_test_sweep(&g_adtests[i]);
        else         run_test(&g_adtests[i]);
    }
    /* --- axis-1 increment ⑦: page-span mem-operand (reuses this PG-on window) --- *
     * A word/dword access straddles the lo/hi page boundary; set_span_pte remaps
     * the hi page to a non-adjacent frame and sweeps its PTE, so the split path is
     * exercised for both the resolve (bytes move across, hi A/D promoted) and the
     * fault (2nd page not-present / RO-write) legs.  fold_out folds err+CR2 + both
     * PTEs + the boundary bytes so the two legs must agree byte-for-byte. */
    g_fault_mode = 6;
    for (i = 0; i < NSPTESTS; i++) {
        if (g_sweep) run_test_sweep(&g_sptests[i]);
        else         run_test(&g_sptests[i]);
    }
    /* --- axis-1 increment ⑧: RO 페이지에서 «폴트한 접근이 A 를 세우나» --- *
     * 증분 ②/⑤ 의 RO-write 폼은 err+CR2 만 접으므로 이 물음은 여기서만 체크섬에 실린다.
     * 여기서는 PTE 를 present+RW=0 으로 두고 A 를 스윕하며, fold 가 접근 «후» PTE 를
     * 접는다.  골든 레그가 VM(=실리콘)이므로 실리콘이 답한다. */
    g_fault_mode = 7;
    for (i = 0; i < NROATESTS; i++) {
        if (g_sweep) run_test_sweep(&g_roatests[i]);
        else         run_test(&g_roatests[i]);
    }
    ((void (*)(void))(void *)g_pgoff)();        /* disable paging (back to flat PM16) */
    g_fault_mode = 0;
}

/* ---- table / stub builders (real mode) ---------------------------------- */
extern void run_suite(void);

static void build_tables(void)
{
    int i;
    g_linbase = ((unsigned long)read_cs()) << 4;
    for (i = 0; i < (int)sizeof(g_gdt); i++) g_gdt[i] = 0;
    set_desc(&g_gdt[SEL_CODE16], g_linbase, 0xFFFFul, 0x9A, 0x00);   /* code16 CPL0 */
    set_desc(&g_gdt[SEL_DATA16], g_linbase, 0xFFFFul, 0x92, 0x00);   /* data16 CPL0 */
    set_desc(&g_gdt[SEL_TIGHT],  g_linbase, 0xFFFFul, 0x92, 0x00);   /* fault-form data16 — limit swept per case */
    set_desc(&g_gdt[SEL_RO],     g_linbase, 0xFFFFul, 0x90, 0x00);   /* read-only data16 (increment ②) — write → #GP */
    set_desc(&g_gdt[SEL_ED],     g_linbase, 0x0000ul, 0x96, 0x00);   /* expand-down data16 (increment ③) — limit swept per case */
    set_desc(&g_gdt[SEL_STK],    g_linbase, 0x0000ul, 0x96, 0x00);   /* expand-down SS (increment ④) — limit swept per case → #SS */
    for (i = 0; i < 32; i++)                                         /* fault capture (16-bit gates) */
        set_gate(&g_idt[i * 8], g_hoff[i], SEL_CODE16, 0x86);
    /* increment ⑤: 4 KB-aligned linear addrs for PD / PT / test page (identity =>
     * phys), the paging enable/disable SMC, the runtime pf_ templates, and the
     * custom #PF (vec 14) handler — override that ONE gate to the pf handler so
     * the base + ①-④ byte-vec capture on the other 31 vectors is unchanged. */
    g_pd_lin   = (g_linbase + (unsigned)(void *)g_pdblock   + 0xFFFul) & ~0xFFFul;
    g_pt_lin   = (g_linbase + (unsigned)(void *)g_ptblock   + 0xFFFul) & ~0xFFFul;
    g_test_lin = (g_linbase + (unsigned)(void *)g_testblock + 0xFFFul) & ~0xFFFul;
    g_test_off = (unsigned short)(g_test_lin - g_linbase);
    g_test_idx = (unsigned short)(g_test_lin >> 12);
    pm_build_pg(g_pgon, g_pgoff, g_pd_lin);
    build_pf_forms();
    build_pf_handler();
    set_gate(&g_idt[14 * 8], (unsigned short)(unsigned)(void *)g_pfhandler, SEL_CODE16, 0x86);
    /* increment ⑦: two adjacent LINEAR test pages (lo + hi) + a NON-adjacent alt
     * frame the hi page's PTE is remapped to.  g_spanblock is over-allocated to 3
     * pages so lo + hi fit after 4 KB alignment AND at least one slack page sits
     * between them and g_altblock, guaranteeing the alt frame is physically
     * non-adjacent to lo (else split-vs-contiguous would be indistinguishable). */
    g_span_lo_lin   = (g_linbase + (unsigned)(void *)g_spanblock + 0xFFFul) & ~0xFFFul;
    g_span_hi_lin   = g_span_lo_lin + 0x1000ul;
    g_span_alt_lin  = (g_linbase + (unsigned)(void *)g_altblock  + 0xFFFul) & ~0xFFFul;
    g_span_lo_idx   = (unsigned short)(g_span_lo_lin >> 12);
    g_span_hi_idx   = (unsigned short)(g_span_hi_lin >> 12);
    g_span_lo_host  = g_spanblock + ((unsigned)(g_span_lo_lin  - g_linbase) - (unsigned)(void *)g_spanblock);
    g_span_alt_host = g_altblock  + ((unsigned)(g_span_alt_lin - g_linbase) - (unsigned)(void *)g_altblock);
    build_span_forms();
    build_roa_forms();
    put_pseudo(g_gdtr, sizeof(g_gdt) - 1, g_linbase + (unsigned)(void *)g_gdt);
    put_pseudo(g_idtr, sizeof(g_idt) - 1, g_linbase + (unsigned)(void *)g_idt);
}

static void build_stub(void) { pm_build_stub(g_stub, g_gdtr, g_idtr, run_suite); }

extern unsigned char in_byte(unsigned int port);
#pragma aux in_byte = "in al, dx" parm [dx] value [al] modify exact [al];
#define PIC1_IMR 0x21
#define PIC2_IMR 0xA1

void main(void)
{
    unsigned cfg;
    unsigned char imr1_save, imr2_save;
    irq_off();
    imr1_save = in_byte(PIC1_IMR); imr2_save = in_byte(PIC2_IMR);
    out_byte(PIC1_IMR, 0xFF); out_byte(PIC2_IMR, 0xFF);   /* hold any latched IRQ */
    out_word(DBG_IODEBUG, DBG_BREAK_CMD);       /* entry BREAK */
    out_word(DBG_IODEBUG, DBG_TSC_PAUSE_CMD);   /* freeze guest time */

    cfg = in_word(DBG_IODEBUG);
    g_sweep = (cfg >> 15) & 1u;
    g_count = cfg & 0x7FFFu;                     /* g_count lives in testcpu_engine.h */

    build_engine();
    pm_build_faultvec_handlers(g_pmfhandler, g_hoff, (void *)&g_fault_vec,
                               (void *)&g_resume_ip, (int)g_sweep);
    build_tables();
    build_stub();

    e9s("[testcpu] begin n="); e9hex(NTESTS, 2);
    e9s(g_sweep ? " sweep count=" : " cksum count=");
    e9hex(g_count ? g_count : (g_sweep ? (unsigned)NPRNG_SWEEP : (unsigned)NPRNG), 4); e9c('\n');

    ((void (*)(void))(void *)g_stub)();         /* real -> PM16 -> run_suite -> real */

    e9s("[testcpu] end\n");
    out_word(DBG_IODEBUG, DBG_TSC_RESUME_CMD);
    out_byte(PIC1_IMR, imr1_save); out_byte(PIC2_IMR, imr2_save);   /* restore PIC for DOS */
    irq_on();
}
