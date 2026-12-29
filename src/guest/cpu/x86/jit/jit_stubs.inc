/* ── ★★§call-stub — 번역 코드 안 겹(C 호출)의 «공용 스텁» 표 ─────────────
 *
 * 자리엔 인자(집이 아닌 스크래치 RSI·R11·R10·R8·R9)와 `mov edi,k`(5) ·
 * `call [rbp + JIT_CALLSTUB_DISP(i)]`(6) 만 남고, 나머지는 여기 열거된 헬퍼마다 «한 벌» 인 스텁 몸에 있다
 * (`jit.c` §call-stub).  축 = 헬퍼 × ret × homes(진입 때 집이 살아 있나 — 살아 있으면 flush/reload).
 *
 * ★**목록이 한 벌이다** (`jit_syms.inc` 의 규율): 방출기(jit_fast · dslc proc)가 `JSTUB_<헬퍼>_<RET>` 라는 이름을 쓰고 이 표가
 *   그 이름을 낸다 — ret 이 어긋나거나 줄이 빠지면 **컴파일이 깨진다** (조용히 다른 꼬리를 타는 길이 없다).
 * ★ret: VALUE = 판정 없음(RAX 가 결과 → 스텁이 reload-8 앞에 `mov rsi,rax`) · BAIL = `test al,al ; jnz` ·
 *   GATE = `test eax,eax ; je`(3-상태) · FAULT = BAIL 모양 + `je_raise_fault(vec, err)`.
 * ★`jit_engine.h` 가 이 파일을 읽어 `jit_vcpu_t.call_stub[]` 의 크기를 정한다 — 순수 X-매크로만 둔다. */
#define JIT_DSL_STUBS(X)                                              \
    /* 종결자 (rip 은 값) */                                            \
    X(JIT_HELPER_SWINT_BAIL,   jit_helper_swint,   BAIL,  0, 0)       \
    X(JIT_HELPER_IRET_BAIL,    jit_helper_iret,    BAIL,  0, 0)       \
    X(JIT_HELPER_RSM_BAIL,     jit_helper_rsm,     BAIL,  0, 0)       \
    X(JIT_HELPER_RETF_BAIL,    jit_helper_retf,    BAIL,  0, 0)       \
    X(JIT_HELPER_CALLF_BAIL,   jit_helper_callf,   BAIL,  0, 0)       \
    X(JIT_HELPER_JMPF_BAIL,    jit_helper_jmpf,    BAIL,  0, 0)       \
    X(JIT_HELPER_CALLFI_BAIL,  jit_helper_callfi,  BAIL,  0, 0)       \
    X(JIT_HELPER_JMPFI_BAIL,   jit_helper_jmpfi,   BAIL,  0, 0)       \
    /* ENTER · HLT */                                                  \
    X(JIT_HELPER_ENTER_BAIL,   jit_helper_enter,   BAIL,  0, 0)       \
    X(JIT_HELPER_HLT_BAIL,     jit_helper_hlt,     BAIL,  0, 0)       \
    /* CR · INVLPG · DR */                                             \
    X(JIT_HELPER_WRCR_VALUE,   jit_helper_wrcr,    VALUE, 0, 0)       \
    X(JIT_HELPER_SPIN_LOOP_VALUE, jit_helper_spin_loop, VALUE, 0, 0)  \
    X(JIT_HELPER_INVLPG_VALUE, jit_helper_invlpg,  VALUE, 0, 0)       \
    X(JIT_HELPER_RDDR_BAIL,    jit_helper_rddr,    BAIL,  0, 0)       \
    X(JIT_HELPER_WRDR_BAIL,    jit_helper_wrdr,    BAIL,  0, 0)       \
    /* 기술자 부류 */                                                  \
    X(JIT_HELPER_LLDT_BAIL,    jit_helper_lldt,    BAIL,  0, 0)       \
    X(JIT_HELPER_LTR_BAIL,     jit_helper_ltr,     BAIL,  0, 0)       \
    X(JIT_HELPER_LAR_BAIL,     jit_helper_lar,     BAIL,  0, 0)       \
    X(JIT_HELPER_LSL_BAIL,     jit_helper_lsl,     BAIL,  0, 0)       \
    X(JIT_HELPER_VERR_BAIL,    jit_helper_verr,    BAIL,  0, 0)       \
    X(JIT_HELPER_VERW_BAIL,    jit_helper_verw,    BAIL,  0, 0)       \
    /* CPUID · TSC · MSR */                                            \
    X(JIT_HELPER_CPUID_BAIL,   jit_helper_cpuid,   BAIL,  0, 0)       \
    X(JIT_HELPER_RDTSC_BAIL,   jit_helper_rdtsc,   BAIL,  0, 0)       \
    X(JIT_HELPER_RDMSR_BAIL,   jit_helper_rdmsr,   BAIL,  0, 0)       \
    X(JIT_HELPER_WRMSR_BAIL,   jit_helper_wrmsr,   BAIL,  0, 0)       \
    /* §dsl-strio 원소 겹 */                                           \
    X(JIT_HELPER_STRIO_IN_ELEM_BAIL,  jit_helper_strio_in_elem,  BAIL, 0, 0) \
    X(JIT_HELPER_STRIO_OUT_ELEM_BAIL, jit_helper_strio_out_elem, BAIL, 0, 0) \
    /* x87 제어 (게이트 3-상태) */                                     \
    X(JIT_HELPER_X87_STCW_GATE, jit_helper_x87_stcw, GATE, 0, 0)      \
    X(JIT_HELPER_X87_STSW_GATE, jit_helper_x87_stsw, GATE, 0, 0)      \
    X(JIT_HELPER_X87_CLEX_GATE, jit_helper_x87_clex, GATE, 0, 0)      \
    X(JIT_HELPER_X87_WAIT_GATE, jit_helper_x87_wait, GATE, 0, 0)      \
    X(JIT_HELPER_X87_LDCW_GATE, jit_helper_x87_ldcw, GATE, 0, 0)      \
    X(JIT_HELPER_X87_INIT_GATE, jit_helper_x87_init, GATE, 0, 0)      \
    X(JIT_HELPER_X87_NOP_GATE,  jit_helper_x87_nop,  GATE, 0, 0)      \
    /* ── 남은 겹 358 자리 (2026-09-18, 사용자 지시) ─────────────────────── */ \
    /* x87 env 폼 · SIMD 게이트 — wrap 몸(집 죽음)의 GATE: c-first 규약 그대로 */ \
    X(JIT_HELPER_X87_ENV_GATE,  jit_helper_x87_env,  GATE, 0, 0)      \
    X(JIT_HELPER_X87_FXSR_GATE, jit_helper_x87_fxsr, GATE, 0, 0)      \
    X(JIT_HELPER_SIMD_GATE_GATE, jit_helper_simd_gate, GATE, 0, 0)    \
    X(JIT_HELPER_SSE_GATE_LOAD_GATE, jit_helper_sse_gate_load, GATE, 0, 0) \
    /* RAW — 인자 손대지 않음 · k 없음 · 판정 없음 · 결과 RAX 그대로.  wrap 몸(집 죽음)의 value 겹: */ \
    /*   `movabs rax ; call rax`(12 B) 가 `call [rbp+d]`(6 B) 로.  첫 인자가 c 가 아닌 겹도 이 규약. */ \
    X(JIT_SIMD_XMM_ENTER_RAW,   jit_simd_xmm_enter,   RAW, 0, 0)      \
    X(JIT_SIMD_XMM_LEAVE_RAW,   jit_simd_xmm_leave,   RAW, 0, 0)      \
    X(JIT_X87_STAGE_COMMIT_RAW, jit_x87_stage_commit, RAW, 0, 0)      \
    X(JIT_HELPER_STR_TOKEN_RAW, jit_helper_str_token, RAW, 0, 0)      \
    X(JIT_HELPER_STR_TOKEN_AGAINST_RAW, jit_helper_str_token_against, RAW, 0, 0) \
    X(JIT_HELPER_STR_SCAN_RAW,  jit_helper_str_scan,  RAW, 0, 0)      \
    X(JIT_HELPER_STR_COPY_RAW,  jit_helper_str_copy,  RAW, 0, 0)      \
    X(JIT_HELPER_STR_FILL_RAW,  jit_helper_str_fill,  RAW, 0, 0)      \
    X(JIT_HELPER_STR_COMMIT_RAW, jit_helper_str_commit, RAW, 0, 0)    \
    X(JIT_HELPER_STR_LAST_RAW,  jit_helper_str_last,  RAW, 0, 0)      \
    X(JIT_HELPER_BULK_COPY_RAW, jit_helper_bulk_copy, RAW, 0, 0)      \
    X(JIT_HELPER_BULK_FILL_RAW, jit_helper_bulk_fill, RAW, 0, 0)      \
    X(JIT_HELPER_BULK_LAST_RAW, jit_helper_bulk_last, RAW, 0, 0)      \
    X(JIT_HELPER_BULK_CMPS_RAW, jit_helper_bulk_cmps, RAW, 0, 0)      \
    X(JIT_HELPER_BULK_SCAS_RAW, jit_helper_bulk_scas, RAW, 0, 0)      \
    X(JIT_HELPER_BULK_PORT_RAW, jit_helper_bulk_port, RAW, 0, 0)      \
    X(JIT_HELPER_STRIO_RUN_RAW, jit_helper_strio_run, RAW, 0, 0)      \
    /* SEGLOAD — 전용 모양: 선택자는 자리가 `push` 로 넘기고(스크래치가 모자란다 — R8~R11 은 calc 지역 값이라 */ \
    /*   스텁이 보존한다), RSI = 세그먼트 번호(IDX 구멍), EDI = k.  판정 = GATE(eax).  `ret 8` 로 돌아온다. */ \
    X(JIT_HELPER_SEGLOAD_SEGLOAD, jit_helper_segload, SEGLOAD, 0, 0)  \
    /* INOUT — 전용 모양: io_gp(bail) → rip = next_rip → inout → rip 되돌림 을 통째로.  RSI = 포트 · */ \
    /*   R11D = 폭|in<<8|imm<<9 · R10D = next_rip(TC 구멍, 절대 rip — 블록 키가 진입 rip 이라) · EDI = k.  rip 폭(2/4)이 축 — `vec` 칸에 싣는다. */ \
    X(JIT_HELPER_INOUT_RW2,     jit_helper_inout,     INOUT, 2, 0)    \
    X(JIT_HELPER_INOUT_RW4,     jit_helper_inout,     INOUT, 4, 0)

enum { JSTUB_RET_VALUE = 0, JSTUB_RET_BAIL, JSTUB_RET_GATE, JSTUB_RET_FAULT, JSTUB_RET_RAW, JSTUB_RET_SEGLOAD, JSTUB_RET_INOUT };
#define JSTUB_E(n, sym, ret, vec, err) JSTUB_##n,
enum { JIT_DSL_STUBS(JSTUB_E) JSTUB_N };
#undef JSTUB_E
/* 칸 = 헬퍼 × homes (진입 때 집이 살아 있나).  `e->homes_live` 는 번역 시점 상수라 방출기가 칸을 고른다. */
#define JIT_CALLSTUB_N          ((unsigned)JSTUB_N * 2u)
#define JSTUB_IDX(n, homes)     ((unsigned)(n) * 2u + ((homes) ? 1u : 0u))
/* §sse-fast — jem 인수 자리 (쉼표 없는 한 인수) */
#define JSTUB_SSE_GL_DISP(h)    ((UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_HELPER_SSE_GATE_LOAD_GATE, (h))))
#define JSTUB_SIMD_GATE_DISP(h) ((UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_HELPER_SIMD_GATE_GATE, (h))))
#define JSTUB_XMM_ENTER_DISP    ((UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_SIMD_XMM_ENTER_RAW, 0u)))
#define JSTUB_XMM_LEAVE_DISP    ((UINT32)JIT_CALLSTUB_DISP(JSTUB_IDX(JSTUB_JIT_SIMD_XMM_LEAVE_RAW, 0u)))
