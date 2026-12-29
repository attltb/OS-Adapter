/*
 * guest/jit_emit.h — bounded x86-64 instruction encoder for the basic-block JIT
 * (DESIGN-JIT §1.1: 자체 x86-64 방출).
 *
 * NOT a general assembler: it encodes only the host forms the JIT and the
 * generated emitters need.  The guest's eight GPRs live in fixed host registers
 * («집», docs/cpu/dsl/DESIGN-RESIDENCY.md §1); the register file (jit_cpu_t) is
 * reached through RBP (JR_BASE), and arithmetic flags stay resident in host
 * EFLAGS (DESIGN-JIT §1.2).
 *
 * Block ABI: see §block-abi below (frameless subroutine, RBP = c, homes live
 * on entry and exit, exit value in ESI).
 *
 * Every emit goes through je_u8(), which bounds-checks against the buffer cap and
 * latches `overflow` instead of writing past the end — a translator that overran
 * simply discards the block.  Header-only static inlines.
 */
#pragma once

/* ── ★★한 명령의 «판정» 한 벌 — **디코더가 채우고 JIT 이 소비한다** ──────────
 *
 * 사용자 결정 (2026-09-06): 「블록 종결 여부도 섀도 여부도 디코더가 판정하게 하자.
 * JIT 은 그걸 소비하는 모델로.」
 *
 * ★전에는 **모델이 분산돼 있었다**: emit 자리 열여섯이 `b` 를 «직접» 고쳤고
 *   (`b->ends_branch = 1` 열셋 · `b->no_chain = 1` 셋), 그림자·소프트끝만 out-파라미터로
 *   나왔다.  그래서 같은 종류의 사실이 **두 통로**로 흘렀다.
 *
 * ★★그 분산의 값을 롤백이 치르고 있었다 — 부분 emit 을 되돌리는 자리 둘이 세 필드를
 *   **손으로 저장·복원**했다 (`save_eb`/`save_nc`/`save_eh`).  `jit_statics_t` 가
 *   잔류에 대해 고친 것과 **정확히 같은 배치**다 (jit.c 의 그 주석): 판정이 «값» 이면
 *   되돌리기가 «안 적용» 이 되고, 필드를 더해도 롤백을 안 건드린다.
 *
 * ★★2층 파생 — 이 판정의 «출처» 가 둘이다:
 *   · 디코더가 «사실» 로 적는 것 — `no_chain`(IRQ 재평가) · `sets_shadow` ·
 *     `opens_window` · 모드 변경의 `ends_soft`.  방출기가 그 자리에서 적는다.
 *   · 방출 함수의 `ripf` 에서 «유도» 되는 것 — `ends_branch`(rip 을 썼다 `JLINK_RIP_SETS`) ·
 *     `ends_soft`(끝까지 못 간다).  `jfd_finish`(jit_fast.inc)가 `e->fx` 로 적는다.
 *   ★jit_emit.h 에 있는 이유: 방출기가 적으려면 emit 상태가 이 판정을 가리켜야 한다
 *     (`fpu_live`·`fps_n` 과 같은 규약 — 굽기 판은 NULL). */
typedef struct {
    UINT8 ends_branch;  /* rip 을 이 명령이 정했다 — 블록이 여기서 끝난다 */
    UINT8 no_chain;     /* 경계로 돌려준다 (IRQ 재평가 · 모드 변경) */
    UINT8 sets_shadow;  /* 1명령 인터럽트 그림자를 세운다 (STI · MOV/POP SS) */
    UINT8 ends_soft;    /* 이 명령까지 하고 끊는다 (rip 은 안 썼다 — 누적 모델) */
    /* ★인터럽트 창을 연다 — «이 명령 뒤» 에서 초인종 `__pic_irq_dirty`(레벨 — 미배달 IRQ)를
     *   보고 울렸으면 여기까지 커밋하고 깨끗이 나간다.  블록은 «안 끊는다».  (`g_jit_exit`
     *   은 홉의 몫 — §irq-window.)
     *   IN/OUT(장치가 IRQ 를 올릴 수 있다) · PAUSE(spin-wait 의 자리).  ★그림자 창(설정자의
     *   다음 명령 뒤)과 **같은 기구·같은 자리**라 번역 루프가 한 창으로 낸다. */
    UINT8 opens_window;
    UINT8 segw_data;    /* ★§flat-axis — ES/SS/DS 를 적재한다: 세그먼트 번호 + 1 (0 = 아니다).  PE 면 §flat-guard 가 적재 뒤 FLAT 을 본다 */
    UINT8 mode_dirty;   /* ★이 명령이 모드 워드의 축을 바꿀 수 있다: 블록을 끝내고(ends_soft 도 같이
                         *   세운다) 다 돌았으면 실행기(드라이버)가 모드를 다시 센다.  (POPF 는 아래 popf_guard 로 옮겼다) */
    UINT8 popf_guard;   /* ★§popf-guard — POPF: 블록을 안 끊는다.  명령 «뒤» 에서 TF 가 섰거나 (CPL3 블록이면) #AC 무장
                         *   (CR0.AM ∧ EFLAGS.AC) 이 블록의 모드와 갈렸을 때만 이 명령까지 커밋하고 나간다 (모드 더럽힘 · rip = 다음) */
} jit_insn_facts_t;

typedef struct {
    UINT8  *buf;       /* executable buffer base (RWX, from pmm_alloc_pages)   */
    UINT32  len;       /* bytes emitted so far                                 */
    UINT32  cap;       /* buffer capacity                                      */
    UINT8   overflow;  /* set once an emit would pass cap (block is discarded) */
    UINT8   host_stack;/* extra host-stack bytes pushed beyond the prologue at *
                        * THIS point (flag-transparent EFLAGS save brackets);  *
                        * a mid-block bail (je_bail_if_fail) unwinds it before  *
                        * the pop-rbx/ret tail.  Balanced back to 0 per bracket */
    /* ★★게스트 FP 가 호스트 FPU 에 «얹혀 있나» — x87 상주.
     *
     * `host_stack` 과 같은 부류의 사실이다: «이 방출 지점» 의 상태이고, 명령을
     * 내는 자리(`jed_fp_bridge`)가 그것을 알아야 프롤로그/에필로그를 «필요한 곳에만»
     * 낸다.  그래서 emit 상태에 얹는다.
     *
     * ★**값이 아니라 포인터다.**  잔류·예산은 `jit_statics_t js` 한 곳에 모여
     *   있고, 명령이 실패하면 번역 루프가 그것을 **통째로 되감는다**
     *   (`e.len = save_len; js = save_js;`).  값을 여기로 옮기면 그 되감기에서
     *   조용히 빠진다 — `e` 는 `len` 만 되감기 때문이다.
     * ★NULL 이면 «상주 개념이 없는 판» 이다 (proc 굽기).  브릿지는 그때 아무것도
     *   안 낸다 — 프롤로그는 proc 의 몸이 아니라 번역 루프가 내는 것이라 옳다. */
    UINT8  *fpu_live;
    /* ★§x87-silicon-trap — 「트랩 가능 자리가 몇 개 놓였나」.  `fpu_live` 와 같은 규약:
     *   포인터이고 대상은 `jit_statics_t` 안이라 명령 되감기가 문다.  NULL 이면
     *   블록이 없는 판(스텁·proc 굽기). */
    UINT8  *fps_n;
    /* ★§imm-patch — 「즉치 자리가 몇 개 놓였나」 (`g_imp[]`).  `fps_n` 과 같은 규약: 포인터이고
     *   대상은 `jit_statics_t` 안이라 명령 되감기가 문다.  NULL 이면 블록이 없는 판 — 안 적는다. */
    UINT8  *imp_n;
    /* ★«블록 안 되돌기» (DESIGN-CHAIN §7-f) 의 나가는 자리 수 (`g_ibx[]`, jit.c).  `imp_n` 과 같은 규약: 포인터이고 대상은
     *   `jit_statics_t` 안이라 명령 되감기가 문다.  NULL 이면 블록이 없는 판 — 블록 안 되돌기를 안 낸다. */
    UINT8  *ibx_n;
    /* ★★2층 파생 — «지금 내는 명령» 의 판정.  `jfd_finish` 가 방출 함수의 `ripf`
     *   에서 `ends_branch`/`ends_soft` 를 유도해 여기 적는다.  `fpu_live` 와 같은 규약:
     *   포인터이고 대상은 번역 루프의 지역 값이라 명령 되감기 = «안 옮김» 이 그대로
     *   문다.  NULL 이면 판정 개념이 없는 판(스텁·proc 굽기) — 아무것도 안 적는다. */
    jit_insn_facts_t *fx;
    /* ── ★★«집이 산다» 비트 (DESIGN-RESIDENCY §12 `homes_live`) ──────────────
     * 컴파일-타임(방출-시점) 상태다: 1 = 게스트 GP 여덟이 고정 집(RAX..RBX·R12~R15)에
     * 살아 있고 파일은 낡았을 수 있다 · 0 = 파일이 정본이고 집은 죽었다.  겹 호출 자리가
     * `je_flush_homes` 로 0 을 만들고 `je_load_homes` 로 1 을 되돌린다. */
    UINT8   homes_live;
    /* ★마지막 이탈 꼬리의 «k 즉치» 자리 (`mov esi, imm32` 의 imm32 오프셋).  꼬리 길이가 집의 생사에
     *   따라 달라지므로(죽어 있으면 reload-8 이 붙는다) 호출처가 `e->len - 6` 류로 «세지 않는다» — 프리미티브가 적는다. */
    UINT32  k_at;
    /* ── ★★§res-dup — «열린 앞 구멍» 의 상태 (DESIGN-PROC §12, 2026-09-21) ────────────────────
     * 쓰기 부류 잔류 접근은 세 구멍이다: 앞(0, 열림) · 본문 A · 중간(11) · 본문 B · 뒤(1).  앞 구멍은
     * 브래킷을 열고 EA 머리·AC·꼬리를 내되 **느린 분기를 이어 두지 않는다** — 자리들을 여기 적어 두면
     * 중간 구멍이 `slow:` 에서 잇는다.  빠른 길은 꼬리에서 본문 A 로 «떨어진다» (점프 0).
     *   ro_open  : 1 = 앞 구멍이 열려 있다 (중간이 닫는다) · ro_proc : 그 접근이 proc 자격이다
     *   ro_seg[] : 세그 게이트 자리 (RSI = «오프셋», base 더하기 전) · ro_lin[] : 꼬리·AC 자리 (RSI = lin)
     *   ro_fl    : 앞 구멍 시점의 flags_live (느린 팔 호출의 bail 병합 축) · ro_body : 본문 A 의 시작 (join 이 되돌아간다)
     *   ro_jdone : 중간 구멍의 `jmp done` 자리 — 뒤 구멍 끝이 메운다. */
    UINT8   ro_open, ro_proc, ro_nseg, ro_nlin, ro_fl, ro_b, ro_dev, ro_direct;   /* ro_b : 앞 구멍이 B 판(§mem-b) — 중간이 slow: 에서 `pop rcx`·브래킷을 연다 */
    UINT32  ro_seg[4];
    UINT32  ro_lin[16];
    UINT32  ro_body, ro_jdone;
    UINT32  ro_tagx;          /* §mmio-first — ro_dev 면 꼬리의 «태그 불일치» 출구 (ro_lin 에 없다 — 중간이 장치 착지로 잇는다) */
    UINT8   ro_z0m;           /* §z0-merge — 앞 구멍이 세그 게이트를 RSI 상위에 실었다: 중간의 착지가 상위를 지우고 다시 가른다 */
    UINT32  ro_land;           /* §island — 앞 구멍이 뒤집은 꼬리의 `jrcxz rel8` 자리를 남겼다 (0 = 없음): 중간이 착지에서 메운다 */
    UINT8   ro_win;           /* §win-frag — 앞 구멍이 창 꼴이었다 (ro_land 은 `lea rdi` 의 rel32 자리): 중간의 본문 A·B 입구가 RSI 를 GS 기준으로 */
    /* §mat-hole — 창 꼴 쓰기의 join 은 본문 A(gs)로 안 돌아간다: 자기 재료 사본(gs 없이 · `ro_reload` 면 R11 ← STRWVAL 먼저) 뒤
     *   `jmp done` — 그 자리들(`ro_jjoin`)을 뒤 구멍이 메운다. */
    const void *ro_mat;
    UINT8   ro_reload, ro_njoin;
    UINT32  ro_jjoin[2];
    /* §win-frag — proc 굽기 (dslc 산출물) 가 건다: 구멍 바로 뒤(`wfa_at`) 첫 `[rsi]` 접근이 적을 자리 (`je_m0_begin`/`_end` · `je_x87_m0`).
     *   jem 꼴의 재료는 사실을 재료 레코드에서 읽는다 (`jmat_wfa1` · `jmat_wfl1`). */
    UINT8  *wfa_slot, *wfl_slot;
    UINT32  wfa_at;
    UINT8   wfa_dst, wfa_pend;
    /* ro_direct : 중간 구멍이 장치 «직행» 착지를 냈다 (§dev-direct) — 뒤 구멍이 KEEP[2] 로 직행/일반을 가른다 */
    /* ★§stub2 — 「스텁 자리가 몇 개 놓였나」 (`g_sts[]`, jit.c).  `imp_n` 과 같은 규약: 포인터이고 대상은 `jit_statics_t` 안이라
     *   명령 되감기가 문다.  NULL 이면 블록이 없는 판(굽기) — 안 적는다. */
    UINT16 *sts_n;
    /* ★§opcall — 「proc `call rel32` 자리가 몇 개 놓였나」 (`g_prc[]`, jit.c) — 같은 규약 (NULL = 블록 없는 판, 안 적는다) */
    UINT16 *prc_n;
} jit_emit_t;

/* Host register encodings (ModRM reg/rm fields). */
#define JR_RAX 0u
#define JR_RCX 1u
#define JR_RDX 2u
#define JR_RBX 3u
#define JR_RSI 6u
#define JR_RDI 7u
#define JR_R8  8u   /* SysV 5th/6th integer args — need REX.B (je_mov_imm/je_movabs) */
#define JR_R9  9u
/* ★스크래치 — RSI · RDI · R8~R11 (RAX·RCX·RDX·RBX·R12~R15 는 게스트 집, RBP 는 JR_BASE — DESIGN-RESIDENCY §1-c).
 *   DSL calc 레인이 지역 변수를 R8~R10 에 앉힌다.  REX.B 가 필요하고, 그것을 안 내면 조용히 하위 레지스터로
 *   접힌다 — 모든 인코더가 `je_rex` 를 지난다. */
#define JR_R10 10u
#define JR_R11 11u
#define JR_RSP 4u    /* 호스트 스택 — 스텁 몸이 자기 프레임(`[rsp+d]`)을 짚을 때만 (§call-stub INOUT).  base 로 쓰면 SIB 가 따라간다 (`je_modrm_d`) */
/* ★RBP = JR_BASE (게스트 CPU 포인터) · R12~R15 = 게스트 ESP·EBP·ESI·EDI 의 집 (고정 매핑 `g_jit_reg_home`,
 *   docs/cpu/dsl/DESIGN-RESIDENCY.md §0).  집은 스크래치가 아니다 — 깨는 코드(proc 의 빌림 · C 호출 괄호)는 대피·복구를
 *   진다.  R12/R13/RBP 는 메모리 base 자리에 특례가 있고(§je_mem · je_modrm_d) 그것을 인코더가 진다. */
#define JR_RBP 5u
#define JR_R12 12u
#define JR_R13 13u
#define JR_R14 14u
#define JR_R15 15u
/* Register-file base.  ★★**RBP** (P1, 2026-09-15 — docs/cpu/dsl/DESIGN-RESIDENCY.md §1-b).
 * 옛 base 는 RBX 였는데, «고정 매핑» 이 RBX 를 게스트 EBX 의 집으로 쓴다.  RBP 는
 * callee-saved 라 겹 호출을 건너고 REX 가 없다; 특례는 «mod=00 불가» 하나뿐이라
 * `[base+disp8]`(mod=01) 인 이 파일의 접근은 바이트가 안 변한다 — `je_load_base0`
 * 류만 `je_mem` 이 disp8=0 으로 +1 B.  프롤로그/에필로그·SIGFPE 핸들러·자체검사가
 * 같이 바뀌었다.  참조는 전부 이 심볼이다 (원시 바이트 0). */
#define JR_BASE JR_RBP

/* ALU group index — both the "OP r,r/m" opcode (idx*8 + 2/3) and the group-1
 * immediate /digit (0x80/0x81 /idx) follow this numbering.  ADC/SBB (idx 2/3)
 * consume the carry-in: the JIT primes host CF = guest CF before emitting them. */
enum { JALU_ADD = 0, JALU_OR = 1, JALU_ADC = 2, JALU_SBB = 3,
       JALU_AND = 4, JALU_SUB = 5, JALU_XOR = 6, JALU_CMP = 7 };

/* 바이트를 구조체 칸으로 쓴다 — `UINT8` 저장은 무엇이든 가리킬 수 있어 컴파일러가 바이트마다 `e->len`·`e->cap` 을 메모리에서
 *   되읽는다 (저장 → 적재 사슬).  이 형의 저장은 `jit_emit_t` 칸과 안 겹친다고 보므로 잇따른 방출이 레지스터에서 이어진다.
 *   버퍼를 읽는 쪽은 모두 바이트 · memcpy 라 순서는 그대로다. */
typedef struct { UINT8 v; } je_byte_t;
static inline void je_u8(jit_emit_t *e, UINT8 b)
{
    if (e->len < e->cap) ((je_byte_t *)(void *)e->buf)[e->len++].v = b;
    else                 e->overflow = 1;
}
/* Copy a pre-baked blob of host bytes verbatim (copy-and-patch: a stencil placed
 * in one memcpy instead of re-running the encoder).  Bounds-checked like je_u8. */
static inline void je_blob(jit_emit_t *e, const UINT8 *src, UINT32 n)
{
    if (e->len + n <= e->cap) { __builtin_memcpy(e->buf + e->len, src, n); e->len += n; }
    else                        e->overflow = 1;
}
static inline void je_u16(jit_emit_t *e, UINT16 v)
{ je_u8(e, (UINT8)v); je_u8(e, (UINT8)(v >> 8)); }
static inline void je_u32(jit_emit_t *e, UINT32 v)
{ je_u16(e, (UINT16)v); je_u16(e, (UINT16)(v >> 16)); }

/* ModRM mod=01 (disp8), rm=JR_BASE, reg=`reg`: operand [base + disp8]. */
/* ★★r8~r15 를 쓰는 형태의 REX — **옵코드 앞**에 나가야 한다 (0x66 뒤).
 * ★없으면 «조용히» reg&7 로 접혀 다른 레지스터가 된다: `JR_R8` 이 RAX 로
 *   인코딩됐고, 그래서 셋째 스크래치 적재가 누산기를 덮어썼다 (2026-08-31,
 *   게스트를 재부팅 루프에 넣은 원인).  틀린 코드를 «내는» 실패라
 *   아무 데서도 안 걸린다 — 그래서 인코더가 알아야 한다.
 * w64 = REX.W · r = ModRM.reg 자리 레지스터 · b = rm/base 자리 레지스터. */
static inline void je_rex(jit_emit_t *e, int w64, UINT8 r, UINT8 b)
{
    UINT8 rex = (UINT8)((w64 ? 0x48u : 0x40u)
                        | ((r & 8u) ? 0x04u : 0u)      /* REX.R */
                        | ((b & 8u) ? 0x01u : 0u));    /* REX.B */
    if (rex != 0x40u) { je_u8(e, rex); }
}

/* ★★**바이트 폭 전용** REX — `w == 1` 일 때 레지스터 4..7 은 REX «없이는»
 * SPL/BPL/SIL/DIL 이 아니라 **AH/CH/DH/BH** 다.  그래서 빈 REX(0x40)라도 내야 한다.
 * ★안 내면 조용히 «다른 레지스터» 가 된다 — 위 r8 접힘과 **같은 부류**이고, 실제로
 *   물었다 (2026-09-06): `je_load_d(…, JR_RSI, 1, JR_RDX, …)` 가 `mov dh,[rdx+…]` 로
 *   나가 **RDX(포인터)의 상위 바이트를 깨뜨렸고**, 뒤이은 `[rdx+16]` 복사가 엉뚱한
 *   기술자를 읽어 Win95 가 스스로 꺼졌다.  틀린 코드를 «내는» 실패라 아무 게이트도
 *   못 잡는다 — 인코더가 알아야 한다. */
static inline void je_rex_b(jit_emit_t *e, UINT8 w, UINT8 r, UINT8 b)
{
    UINT8 rex = (UINT8)(0x40u | ((w == 8u) ? 0x08u : 0u)
                        | ((r & 8u) ? 0x04u : 0u)
                        | ((b & 8u) ? 0x01u : 0u));
    /* 바이트 폭이고 레지스터가 4..7 이면 «빈» REX 도 뜻이 있다 (SPL..DIL). */
    if (rex != 0x40u || (w == 1u && ((r & 0xCu) == 4u || (b & 0xCu) == 4u)))
        { je_u8(e, rex); }
}

static inline void je_modrm_mem(jit_emit_t *e, UINT8 reg, INT8 disp)
{
  je_u8(e, (UINT8)(0x40u | ((reg & 7u) << 3) | JR_BASE)); je_u8(e, (UINT8)disp); }
/* ModRM mod=11 (register-direct): reg=`reg`, rm=`rm`. */
static inline void je_modrm_rr(jit_emit_t *e, UINT8 reg, UINT8 rm)
{
  je_u8(e, (UINT8)(0xC0u | ((reg & 7u) << 3) | (rm & 7u))); }
/* ModRM mod=11 with an **opcode extension** (/digit) in the reg field — 레지스터가 아니다. */
static inline void je_modrm_ext(jit_emit_t *e, UINT8 digit, UINT8 rm)
{
  je_u8(e, (UINT8)(0xC0u | ((digit & 7u) << 3) | (rm & 7u))); }

#define JR_NONE 0xFFu   /* je_mem: base/index «없음» */

/* ★★ModRM(+SIB)(+disp) for [base + index*2^scale + disp] — 모든 레지스터에 옳다.
 * `fixed`=1 은 «구멍용 고정 모양»: 항상 SIB, 항상 mod∈{01,10} — 그래야 base/index 구멍에
 * R12/R13/RBP 가 들어와도 길이가 안 변한다 (DESIGN-RESIDENCY §1-a).  disp 가 int8 이면
 * disp8, 아니면 disp32 (그 선택은 굽는 시점의 값이라 모양의 일부다).
 * `fixed`=0 은 가장 짧은 옳은 형태.  ★REX 는 여기서 안 낸다 — 호출자가 `je_rex_x` 로
 * (reg/index/base 의 상위 비트를 다 알아야 해서). */
static inline void je_mem(jit_emit_t *e, UINT8 reg, UINT8 base, UINT8 index,
                          UINT8 scale, int disp, int fixed)
{
    UINT8 has_idx = (UINT8)(index != JR_NONE);
    UINT8 mod;
    if (base == JR_NONE) {                        /* [index*s + disp32] — mod=00, SIB base=101 */
        je_u8(e, (UINT8)(0x04u | ((reg & 7u) << 3)));
        je_u8(e, (UINT8)((scale << 6) | ((has_idx ? (index & 7u) : 4u) << 3) | 5u));
        je_u32(e, (UINT32)disp);
        return;
    }
    if (disp == 0 && !fixed && (base & 7u) != 5u) mod = 0u;           /* RBP/R13 는 mod00 불가 */
    else if (disp >= -128 && disp <= 127)          mod = 1u;
    else                                           mod = 2u;
    if (has_idx || fixed || (base & 7u) == 4u) {  /* SIB */
        je_u8(e, (UINT8)((mod << 6) | ((reg & 7u) << 3) | 4u));
        je_u8(e, (UINT8)((scale << 6) | ((has_idx ? (index & 7u) : 4u) << 3) | (base & 7u)));
    } else {
        je_u8(e, (UINT8)((mod << 6) | ((reg & 7u) << 3) | (base & 7u)));
    }
    if (mod == 1u)      je_u8(e, (UINT8)disp);
    else if (mod == 2u) je_u32(e, (UINT32)disp);
}
/* REX with W/R/X/B — `je_rex_b` 의 index(REX.X) 판.  같은 바이트 폭 규칙. */
static inline void je_rex_x(jit_emit_t *e, UINT8 w, UINT8 r, UINT8 x, UINT8 b)
{
    UINT8 rex = (UINT8)(0x40u | ((w == 8u) ? 0x08u : 0u)
                        | ((r & 8u) ? 0x04u : 0u)
                        | ((x != JR_NONE && (x & 8u)) ? 0x02u : 0u)
                        | ((b != JR_NONE && (b & 8u)) ? 0x01u : 0u));
    if (rex != 0x40u || (w == 1u && ((r & 0xCu) == 4u || (b != JR_NONE && (b & 0xCu) == 4u))))
        { je_u8(e, rex); }
}

/* ---- guest register-file <-> host register transfers ---------------------- *
 * width: 1 (8-bit, low byte of the addressed slot/sub-slot), 2 (16), 4 (32).  *
 * A 32-bit store also zeroes the slot's upper 32 bits (jit lreg_write GPR32 *
 * semantics); 8/16-bit stores preserve the slot's other bytes.               */

static inline void je_load(jit_emit_t *e, UINT8 hr, UINT8 w, INT8 disp)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex(e, 0, hr, JR_BASE);
    je_u8(e, w == 1 ? 0x8A : 0x8B);     /* mov hr, [rdi+disp] (zero-ext for w=4) */
    je_modrm_mem(e, hr, disp);
}
static inline void je_store(jit_emit_t *e, UINT8 hr, UINT8 w, INT8 disp)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex(e, 0, hr, JR_BASE);
    je_u8(e, w == 1 ? 0x88 : 0x89);     /* mov [rdi+disp], hr */
    je_modrm_mem(e, hr, disp);
    if (w == 4) {                        /* zero the slot's upper 32 bits */
        je_u8(e, 0xC7); je_modrm_mem(e, 0, (INT8)(disp + 4)); je_u32(e, 0);
    }
}
/* mov hr32, imm32 (zero-extends into the 64-bit host reg). */
static inline void je_mov_imm(jit_emit_t *e, UINT8 hr, UINT32 imm)
{
  if (hr & 8u) { je_u8(e, 0x41u); }   /* REX.B for r8-r15 (hr<8: unchanged) */
  je_u8(e, (UINT8)(0xB8u + (hr & 7u))); je_u32(e, imm); }

/* Immediate store into a register-file slot at width w (mov mem, imm). */
static inline void je_store_imm(jit_emit_t *e, UINT8 w, INT8 disp, UINT32 imm)
{
    if (w == 1) { je_u8(e, 0xC6); je_modrm_mem(e, 0, disp); je_u8(e, (UINT8)imm); return; }
    if (w == 2) { je_u8(e, 0x66); je_u8(e, 0xC7); je_modrm_mem(e, 0, disp); je_u16(e, (UINT16)imm); return; }
    je_u8(e, 0xC7); je_modrm_mem(e, 0, disp); je_u32(e, imm);          /* low 32 */
    je_u8(e, 0xC7); je_modrm_mem(e, 0, (INT8)(disp + 4)); je_u32(e, 0); /* high 32 zero */
}

/* ---- ALU on host registers (result flags land in host RFLAGS) ------------- */

/* OP hr_dst, hr_src   (hr_dst = hr_dst OP hr_src), idx = JALU_*. */
/* ★★`w == 8` 은 **REX.W** 다.  안 내면 64비트 값이 조용히 하위 32비트로 접히고,
 * 그건 포인터 산술에서 곧바로 «잘린 주소 역참조» 가 된다 (`add edx, eax` 로 나가 SIGSEGV).
 * `je_test_rr` 도 같은 규칙을 진다. */
static inline void je_alu_rr(jit_emit_t *e, UINT8 idx, UINT8 w, UINT8 hr_dst, UINT8 hr_src)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_b(e, w, hr_dst, hr_src);
    je_u8(e, (UINT8)(idx * 8u + (w == 1 ? 2u : 3u)));   /* OP r, r/m */
    je_modrm_rr(e, hr_dst, hr_src);
}
/* OP hr_dst, imm   (group 1: 0x80/0x81 /idx). */
static inline void je_alu_ri(jit_emit_t *e, UINT8 idx, UINT8 w, UINT8 hr_dst, UINT32 imm)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_b(e, w, 0, hr_dst);          /* reg 자리는 확장 번호(/idx) — REX.R 아님 */
    je_u8(e, w == 1 ? 0x80 : 0x81);
    je_modrm_ext(e, idx, hr_dst);
    if (w == 1)      je_u8(e, (UINT8)imm);
    else if (w == 2) je_u16(e, (UINT16)imm);
    else             je_u32(e, imm);
}
/* TEST hr_dst, hr_src   (0x84/0x85; symmetric). */
static inline void je_test_rr(jit_emit_t *e, UINT8 w, UINT8 hr_dst, UINT8 hr_src)
{
    if (w == 2) je_u8(e, 0x66);
    /* w == 8 은 REX.W — 포인터 NULL 검사(§store-native)에서 필요하다.  없으면
     * 하위 32비트만 보고 «NULL» 로 오판할 수 있다. */
    je_rex_b(e, w, hr_src, hr_dst);
    je_u8(e, w == 1 ? 0x84 : 0x85);
    je_modrm_rr(e, hr_src, hr_dst);
}
/* TEST hr_dst, imm   (0xF6/0xF7 /0). */
static inline void je_test_ri(jit_emit_t *e, UINT8 w, UINT8 hr_dst, UINT32 imm)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_b(e, w, 0, hr_dst);
    je_u8(e, w == 1 ? 0xF6 : 0xF7);
    je_modrm_ext(e, 0, hr_dst);
    if (w == 1)      je_u8(e, (UINT8)imm);
    else if (w == 2) je_u16(e, (UINT16)imm);
    else             je_u32(e, imm);
}
/* NEG hr   (0xF6/0xF7 /3). */
static inline void je_neg(jit_emit_t *e, UINT8 w, UINT8 hr)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex(e, 0, 0, hr);
    je_u8(e, w == 1 ? 0xF6 : 0xF7);
    je_modrm_ext(e, 3, hr);
}
/* IMUL r, r/m  (2-operand, 0F AF /r) — reg field = dst, rm = src.  Width 2/4
 * only (no byte form).  Sets CF/OF (product overflows w); SF/ZF/AF/PF undefined. */
static inline void je_imul_rr(jit_emit_t *e, UINT8 w, UINT8 hr_dst, UINT8 hr_src)
{ if (w == 2) je_u8(e, 0x66); je_rex(e, 0, hr_dst, hr_src);
  je_u8(e, 0x0F); je_u8(e, 0xAF); je_modrm_rr(e, hr_dst, hr_src); }
/* IMUL r, r/m, imm  (3-operand, 0x69 /r iz) — dst = src * imm, sign-extended imm
 * at width w (2→imm16, 4→imm32).  Same flag semantics as je_imul_rr. */
static inline void je_imul_rri(jit_emit_t *e, UINT8 w, UINT8 hr_dst, UINT8 hr_src, UINT32 imm)
{ if (w == 2) je_u8(e, 0x66); je_rex(e, 0, hr_dst, hr_src);
  je_u8(e, 0x69); je_modrm_rr(e, hr_dst, hr_src);
  if (w == 2) je_u16(e, (UINT16)imm); else je_u32(e, imm); }

/* One-operand MUL/IMUL/DIV/IDIV  (0xF6/0xF7 /sub) on host reg hr — sub = 4 MUL,
 * 5 IMUL, 6 DIV, 7 IDIV.  Implicit acc/result regs are host AL/AX:DX/EAX:EDX (the
 * caller loads the guest acc into RAX and stores RAX[+RDX] back).  MUL/IMUL set
 * CF/OF; DIV/IDIV fault (#DE) and must be guarded by the caller. */
static inline void je_muldiv(jit_emit_t *e, UINT8 sub, UINT8 w, UINT8 hr)
{ if (w == 2) je_u8(e, 0x66); je_rex(e, 0, 0, hr);
  je_u8(e, w == 1 ? 0xF6 : 0xF7); je_modrm_ext(e, sub, hr); }

/* NOT hr   (0xF6/0xF7 /2) — affects no flags (unlike NEG). */
static inline void je_not(jit_emit_t *e, UINT8 w, UINT8 hr)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex(e, 0, 0, hr);
    je_u8(e, w == 1 ? 0xF6 : 0xF7);
    je_modrm_ext(e, 2, hr);
}
/* SHL/SHR/SAR hr, imm8  (0xC0/0xC1 /sub ib; sub = 4 SHL, 5 SHR, 7 SAR) at width
 * w.  Sets CF/SF/ZF/PF (and OF for count 1) exactly like the guest — the host IS
 * x86.  Caller must not emit a count whose low 5 bits are 0 (a 0 count leaves
 * flags untouched; the JIT handles that as a no-op instead). */
static inline void je_shift_ri(jit_emit_t *e, UINT8 sub, UINT8 w, UINT8 hr, UINT8 imm)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_b(e, w, 0, hr);
    je_u8(e, w == 1 ? 0xC0 : 0xC1);
    je_modrm_ext(e, sub, hr);
    je_u8(e, imm);
}

/* MOVZX/MOVSX hr_dst, hr_src  (0F B6/B7/BE/BF /r): extend the low srcw bytes of
 * hr_src into hr_dst at dstw (2→16-bit dest via 0x66, 4→32-bit zero-extends to
 * 64).  Callers use RAX as hr_src so the 8-bit source never hits the AH/SPL
 * no-REX byte-register hazard. */
static inline void je_movx_rr(jit_emit_t *e, UINT8 hr_dst, UINT8 hr_src,
                              UINT8 srcw, UINT8 dstw, BOOLEAN sign)
{
    if (dstw == 2) je_u8(e, 0x66);
    /* ★원천이 «바이트» 면 rm 자리 4..7 은 REX 없이는 AH/CH/DH/BH 다 (je_rex_b). */
    je_rex_b(e, srcw, hr_dst, hr_src);
    je_u8(e, 0x0F);
    je_u8(e, sign ? (srcw == 1 ? 0xBE : 0xBF) : (srcw == 1 ? 0xB6 : 0xB7));
    je_modrm_rr(e, hr_dst, hr_src);
}


/* Prime host CF from guest c->rflags bit 0:  bt dword [base + rflags_disp], 0
 * (0F BA /4 ib).  Used before INC/DEC (CF carry-through) and ADC/SBB (carry-in)
 * when the block has no live host flags — leaves OF/SF/ZF/AF/PF undefined, which
 * the following INC/DEC/ADC/SBB fully overwrites. */

/* ---- block-end host-flags -> c->rflags merge ------------------------------ *
 * Captures the live host arithmetic flags (CF/PF/AF/ZF/SF/OF = mask 0x8D5) and *
 * splices them into c->rflags, preserving every other (system/reserved) bit.   *
 * MUST be emitted before any flag-clobbering tail (it captures first via        *
 * pushfq), and the preceding non-ALU emits (mov/movzx/store) leave flags        *
 * intact, so the last ALU op's flags are the ones merged.  Uses rax+rcx (dead   *
 * at block end).  rflags_disp = offsetof(jit_cpu_t, rflags). */
#define JIT_FLAGS_ARITH  0x8D5u
/* Splice the host arithmetic flags selected by `mask` into c->rflags, preserving
 * every other bit.  mask = JIT_FLAGS_ARITH for a full producer; a partial mask
 * (e.g. CF|OF = 0x801 for rotates, which leave SF/ZF/AF/PF untouched) merges only
 * those bits so the rest of c->rflags survives. */
/* ★★스크래치는 **RSI·RDI** 다 (DESIGN-RESIDENCY §1-c) — RAX·RCX 는 고정 매핑에서
 *   게스트 EAX·ECX 의 집이다.  플래그 병합/적재는 명령
 *   머리·블록 끝·겹 호출 앞뒤에서만 나고 그 자리에서 RSI/RDI 는 언제나 죽어 있다
 *   (접근 꼬리의 포인터는 접근 «안» 에서만 산다). */
static inline void je_flags_merge_mask(jit_emit_t *e, INT8 rflags_disp, UINT32 mask)
{
    je_u8(e, 0x9C);                                   /* pushfq                 */
    je_u8(e, 0x5E);                                   /* pop rsi  (host flags)  */
    je_u8(e, 0x48); je_u8(e, 0x8B); je_modrm_mem(e, JR_RDI, rflags_disp); /* mov rdi,[base+d] */
    je_u8(e, 0x48); je_u8(e, 0x81); je_modrm_ext(e, 4, JR_RDI);            /* and rdi, imm32  */
    je_u32(e, ~mask);                                 /* ...~mask (sign-ext to 64) */
    je_u8(e, 0x48); je_u8(e, 0x81); je_modrm_ext(e, 4, JR_RSI);            /* and rsi, imm32  */
    je_u32(e, mask);                                  /* ...mask                 */
    je_u8(e, 0x48); je_u8(e, 0x09); je_modrm_rr(e, JR_RSI, JR_RDI);       /* or rdi, rsi     */
    je_u8(e, 0x48); je_u8(e, 0x89); je_modrm_mem(e, JR_RDI, rflags_disp); /* mov [base+d],rdi */
}
static inline void je_flags_merge(jit_emit_t *e, INT8 rflags_disp)
{ je_flags_merge_mask(e, rflags_disp, JIT_FLAGS_ARITH); }

/* host EFLAGS <- guest c->rflags arithmetic bits (CF/PF/AF/ZF/SF/OF) — the
 * inverse of je_flags_merge.  Primes the host condition flags for a flag
 * CONSUMER (cmovcc / Jcc) emitted where the block has NO live host flags: a
 * block-LEADING Jcc, common right after a REP string terminator (`repe cmpsb;
 * je`) or in a Jcc chain.  Masks to the arithmetic set (0x8D5) so DF/IF/AC/TF
 * are cleared in the host — no string-direction, #AC or single-step side effects
 * inside the emitted block.  Clobbers RAX + one balanced push/pop slot.  The
 * consumer must follow immediately (intervening MOV/MOVZX/LEA leave flags
 * intact); a flag PRODUCER would overwrite these, so don't pair it with one. */
/* ★★`popfq` 를 안 쓴다.  `mov esi,[rflags] ; and ; push ; popfq` 의 popfq 는 마이크로코드 ≈20~30 cyc 라
 *   소비자-먼저 블록(§fcls C, 2~12 %)의 죽은 진입마다 그 값이 든다.  그래서 여섯을 «정의된 짧은 명령» 으로 올린다:
 *     OF — `bt [rflags],11` (CF ← OF 비트) ; `mov al,7Fh ; adc al,0`  → 0x7F+1 = 0x80 이면 OF=1, 0x7F+0 이면 OF=0 (SF/ZF/AF/PF/CF 는 잠시)
 *     SF ZF AF PF CF — `mov ah,[rflags] ; sahf` (rflags 하위 바이트의 비트 7·6·4·2·0 = LAHF 배치 그대로; sahf 는 OF 를 안 건드린다)
 *   RAX 는 EAX 의 집이라 RSI 에 대피했다 되돌린다 — 깨는 것은 전과 같이 RSI 뿐.  ≈7 명령, popfq 0.
 *   DF/IF/AC/TF 는 애초에 안 올렸다 (옛 판의 `and 0x8D5` 와 같은 뜻 — 호스트 문자열 방향·#AC·단일 스텝에 안 닿는다). */
/* `je_load_flags` 의 길이 (mov·bt·mov·adc·mov·sahf·mov = 3+5+2+2+3+1+3) — §flags-resident 의 용량 검사가 쓴다. */
#define JIT_FLAGS_LOAD_LEN 19u
static inline void je_load_flags(jit_emit_t *e, INT8 rflags_disp)
{
    je_u8(e, 0x48); je_u8(e, 0x89); je_u8(e, 0xC6);                          /* mov rsi, rax   (EAX 의 집 대피) */
    je_u8(e, 0x0F); je_u8(e, 0xBA); je_modrm_mem(e, 4, rflags_disp); je_u8(e, 11);   /* bt dword [rflags], 11 → CF = OF */
    je_u8(e, 0xB0); je_u8(e, 0x7F);                                          /* mov al, 7Fh    */
    je_u8(e, 0x14); je_u8(e, 0x00);                                          /* adc al, 0      → OF = 옛 CF */
    je_u8(e, 0x8A); je_modrm_mem(e, 4, rflags_disp);                         /* mov ah, [rflags] (하위 바이트) */
    je_u8(e, 0x9E);                                                          /* sahf           → SF ZF AF PF CF */
    je_u8(e, 0x48); je_u8(e, 0x89); je_u8(e, 0xF0);                          /* mov rax, rsi   (되돌림) */
}

/* Flag-transparent bracket: save host EFLAGS so a following clobbering sequence (a
 * mem-access helper CALL, a TLB-check bit-op tail) leaves the CALLER's flags intact.
 * pushfq is 8 bytes, which would unalign the inner CALL (the prologue keeps RSP%16==0),
 * so a matching `sub rsp,8` pad restores 16-alignment; the +16 is recorded in host_stack
 * so a mid-bracket je_bail_if_fail unwinds it.  Uses NO GPR (unlike je_load_flags), so
 * the bracketed code may use any register freely. */
static inline void je_eflags_save(jit_emit_t *e)
{
    je_u8(e, 0x9C);                                   /* pushfq                 */
    je_u8(e, 0x48); je_u8(e, 0x83); je_u8(e, 0xEC); je_u8(e, 0x08);  /* sub rsp, 8 (align) */
    e->host_stack = (UINT8)(e->host_stack + 16u);
}
/* ★§flags-resident — 방출 함수 본문의 «문 괄호» 열기: `je_eflags_save` 와 같은 16 B 모양이되 정렬 패드를 `lea` 로 —
 * `sub rsp,8` 은 방금 저장한 플래그를 호스트에서 깬다.  괄호 안의 첫 깨뜨림 «전» 에 게스트 플래그를 읽는 줄이 있을 수 있다. */
static inline void je_eflags_save_n(jit_emit_t *e)
{
    je_u8(e, 0x9C);                                                           /* pushfq                  */
    je_u8(e, 0x48); je_u8(e, 0x8D); je_u8(e, 0x64); je_u8(e, 0x24); je_u8(e, 0xF8);   /* lea rsp, [rsp-8] (align) */
    e->host_stack = (UINT8)(e->host_stack + 16u);
}
/* ★§flags-resident — 방출 함수 본문의 «문 괄호» 복원: `popfq`(마이크로코드 ≈20~30 cyc) 대신 `je_load_flags` 와 같은
 * 모양으로 산술 여섯을 스택의 이미지에서 올린다.  이미지 = `je_eflags_save` 의 pushfq 값 ([rsp+8]).
 *   push rax ; bt dword [rsp+16],11 ; mov al,7Fh ; adc al,0 ; mov ah,[rsp+16] ; sahf ; pop rax ; lea rsp,[rsp+16]
 * ★깨는 레지스터가 없다 (RAX 는 스택으로 대피).  끝의 스택 정리는 `lea` — `add` 는 방금 올린 플래그를 깬다.
 * ★DF/IF/TF/AC 는 안 되돌린다 — 괄호 안의 본문은 그 비트를 안 바꾼다 (`je_load_flags` 와 같은 전제). */
static inline void je_eflags_restore_sahf(jit_emit_t *e)
{
    je_u8(e, 0x50);                                                           /* push rax                */
    je_u8(e, 0x0F); je_u8(e, 0xBA); je_u8(e, 0x64); je_u8(e, 0x24); je_u8(e, 0x10); je_u8(e, 11);   /* bt dword [rsp+16], 11 */
    je_u8(e, 0xB0); je_u8(e, 0x7F);                                           /* mov al, 7Fh             */
    je_u8(e, 0x14); je_u8(e, 0x00);                                           /* adc al, 0 → OF          */
    je_u8(e, 0x8A); je_u8(e, 0x64); je_u8(e, 0x24); je_u8(e, 0x10);           /* mov ah, [rsp+16]        */
    je_u8(e, 0x9E);                                                           /* sahf → SF ZF AF PF CF   */
    je_u8(e, 0x58);                                                           /* pop rax                 */
    je_u8(e, 0x48); je_u8(e, 0x8D); je_u8(e, 0x64); je_u8(e, 0x24); je_u8(e, 0x10);   /* lea rsp, [rsp+16] */
    e->host_stack = (UINT8)(e->host_stack - 16u);
}
static inline void je_eflags_restore(jit_emit_t *e)
{
    je_u8(e, 0x48); je_u8(e, 0x83); je_u8(e, 0xC4); je_u8(e, 0x08);  /* add rsp, 8 */
    je_u8(e, 0x9D);                                   /* popfq                  */
    e->host_stack = (UINT8)(e->host_stack - 16u);
}


/* ---- block frame + helper-CALL ABI (memory path) -------------------------- *
 * Prologue pins the jit_cpu_t* (RDI) in RBX (callee-saved, survives CALLs).  *
 * A block returns the count of fully-committed guest instructions in EAX: the   *
 * epilogue sets it to the block length; a mid-block memory fault bails early     *
 * with the count committed so far so the dispatcher can rewind RIP and let the  *
 * JIT redo (and fault-deliver) the faulting instruction.  The single    *
 * push keeps RSP 16-aligned at the inner CALLs (entry RSP%16==8 → after push     *
 * ==0 → correct before `call`). */
/* ══ ★★§block-abi — 블록 ABI (DESIGN-RESIDENCY §2 · DESIGN-CHAIN §6) ═══════════════════════════════
 *
 * 블록은 «프레임 없는 서브루틴» 이다.  프롤로그·에필로그가 **호출자**(드라이버 `jit_driver` · C 축의
 * 트램펄린 `jit_call_block`)에 있다:
 *   진입: RBP = c · 집 여덟이 레지스터에 산다 · RSP ≡ 0 (mod 16) · 호스트 EFLAGS = 게스트 (§flags-resident — 드라이버가 올린다).
 *   이탈: `ret` · **ESI = 이탈값** (done · 종류 · 출구 사이클 — `JIT_RET_*`) · 집 여덟이 레지스터에 산다 (호출자가 flush-8) · RBP 그대로.
 * ★반환값이 ESI 인 이유: EAX 는 게스트 EAX 의 집이라 값을 실을 수 없다 (집이 산 채로 나가야 호출자의
 *   flush-8 이 옳다).  ESI 는 이탈 시점에 죽어 있는 스크래치다.
 * ★집이 «죽은» 자리(겹 직후 · 스텁 안 · wrap 몸)에서 나갈 땐 reload-8 을 먼저 낸다 — 파일이 정본이니
 *   파일에서 되올리면 호출자의 flush-8 이 같은 값을 되쓴다.  이탈 자리마다 손으로 적지 않고 아래
 *   `je_exit_to_c(e, homes_live_now)` 하나가 진다.
 * ★프롤로그는 «없다» — `je_prologue` 는 바이트를 안 낸다 (이름만 남겨 자리를 표시한다). */
static inline void je_prologue(jit_emit_t *e)
{
    (void)e;                                          /* ★프레임은 호출자의 것 — 바이트 0 */
}
/* ── 블록을 떠나는 마지막 바이트는 **한 프리미티브**다 ─────────────────────────────
 * 블록 안의 이탈 넷(`je_epilogue`·`je_bail_if_fail`·`_flags`·`_selfmod`)과 아레나 밖 스텁의 bail
 * 꼬리(§res-slow-stub·§call-stub·§x87-slow-stub)가 전부 여기로 수렴한다.  SIGFPE 핸들러가 블록 끝의
 * 이 꼬리(마지막 `ret`)로 «뛰어» 나가므로 그 길이도 여기서 이름 짓는다 (`JE_EXIT_TAIL_LEN`).
 * ★반환값 규약 (DESIGN-CHAIN §6): ESI = done(커밋한 명령 수, ≤ JIT_MAX_INSN) · 이탈 «종류»(`JIT_RET_KIND_*`) ·
 *   §pacer 출구 사이클 — 칸 경계는 아래 `JIT_RET_*_SHIFT`.  «나온 블록» 은 vcpu 의 `cur` 칸(`jit_vcpu_t.cur`)이다 — 스텁 몸은
 *   공용이라 블록을 즉치로 못 싣고, 드라이버도 그 칸으로 «지금 블록» 을 안다.  그래서 k 를 런타임에 받는 스텁 출구는
 *   사이클을 즉치로 못 굽고 `je_exit_cyc_dyn` 이 그 블록의 표에서 읽어 싣는다. */
#define JE_EXIT_TAIL_LEN 1u                           /* ret */
/* 집 여덟을 파일에서 되올린다 — `e->homes_live` 는 «안 건드린다» (이탈은 갈래라 폴스루의 비트가 정본). */
static inline void je_exit_load_homes(jit_emit_t *e)
{
    static const UINT8 home[8] = { 0u, 1u, 2u, 3u, 12u, 13u, 14u, 15u };
    unsigned s;
    for (s = 0; s < 8u; s++) {
        je_rex(e, 0, home[s], JR_BASE);
        je_u8(e, 0x8B);
        je_modrm_mem(e, home[s], (INT8)(8 * (int)s));      /* mov r32, [rbp+8s] (0 확장) */
    }
}
/* ★§exit-rsp — 0 이 아니면 출구가 RSP 를 vcpu `exit_rsp` 칸(블록 진입 RSP — 드라이버·트램펄린이 적는다)에서 되돌린다.
 *   공용 기계(셸·느린 스텁·stub2·자리 레인 proc)와 proc 굽기 동안만 켠다 — 그 출구는 어느 깊이에서든 나간다 (proc 안 · 겹 호출 안).
 *   블록의 평범한 출구는 깊이가 확실하니 끈 채로 굽는다 (블록 바이트 불변). */
__attribute__((weak)) int g_je_exit_rsp_disp;
static inline void je_exit_to_c(jit_emit_t *e, BOOLEAN homes_live_now)
{
    if (!homes_live_now) je_exit_load_homes(e);       /* 파일 정본 → 레지스터 (호출자가 flush-8 한다) */
    if (g_je_exit_rsp_disp) {
        /* §prc-k — 바깥 proc 자리의 반환 주소 [exit_rsp−8] → bail_ret (= exit_rsp 칸 + 8) · RSP 를 되돌리기 «전» 에 (뒤면 스택 꼭대기 밖이다).
         *   proc 안에서 나온 bail 은 k 가 표지(JIT_K_RT)이고, C 가 이 주소로 블록의 proc 호출 자리 표에서 k 를 찾는다.  아니면 안 읽는다. */
        je_u8(e, 0x4C); je_u8(e, 0x8B); je_u8(e, 0x9D); je_u32(e, (UINT32)g_je_exit_rsp_disp);         /* mov r11, [rbp+exit_rsp] */
        je_u8(e, 0x4D); je_u8(e, 0x8B); je_u8(e, 0x5B); je_u8(e, 0xF8);                                  /* mov r11, [r11-8] */
        je_u8(e, 0x4C); je_u8(e, 0x89); je_u8(e, 0x9D); je_u32(e, (UINT32)g_je_exit_rsp_disp + 8u);    /* mov [rbp+bail_ret], r11 */
        je_u8(e, 0x48); je_u8(e, 0x8B); je_u8(e, 0xA5); je_u32(e, (UINT32)g_je_exit_rsp_disp);         /* mov rsp, [rbp+exit_rsp] */
    }
    je_u8(e, 0xC3);                                   /* ret                    */
}
/* 이탈값의 칸 경계 (jit_block.inc `JIT_RET_*`): done 0–10 · 종류 11–13 · §pacer 출구 사이클 14–31. */
#define JIT_RET_KIND_SHIFT  11u
#define JIT_RET_CYC_SHIFT   14u
#define JIT_RET_CYC_MAX     0x3FFFFu
/* ★§pacer — 출구 사이클 (이탈값 v · «뛴» 출구인가) → 즉치의 사이클 칸.  페이서가 꺼지면 NULL 이라 출구 바이트가 그대로다.
 *   명령 레코드가 없는 방출(굽기 · 상한 재기)이면 0 을 돌려준다 — 즉치 폭은 같으니 모양이 안 갈린다. */
__attribute__((weak)) UINT32 (*g_je_exit_cyc)(UINT32 v, BOOLEAN taken);
/* `mov esi, v` — 이탈값.  ★그 imm32 의 자리를 `e->k_at` 에 적는다 (ksite 구멍의 정본). */
static inline UINT32 je_exit_v(UINT32 v, BOOLEAN taken)
{
    if (g_je_exit_cyc) v |= g_je_exit_cyc(v, taken) << JIT_RET_CYC_SHIFT;
    return v;
}
static inline void je_exit_value_t(jit_emit_t *e, UINT32 v, BOOLEAN taken)
{
    v = je_exit_v(v, taken);
    je_u8(e, 0xBE); e->k_at = e->len; je_u32(e, v);   /* mov esi, imm32          */
}
static inline void je_exit_value(jit_emit_t *e, UINT32 v) { je_exit_value_t(e, v, FALSE); }
/* ── ★★이탈의 «집» (DESIGN-RESIDENCY §12 ②) ────────
 * 블록을 떠나는 모든 자리는 아래 꼬리 프리미티브 넷으로 수렴한다 (`je_epilogue` ·
 * `je_bail_if_fail` · `je_bail_if_fail_flags` · `je_bail_if_selfmod`).  집이 «죽어 있으면 reload-8» 을
 * 먼저 낸다 — flush 는 호출자(드라이버/트램펄린)가 한 번 한다.
 * ★집의 표는 이 파일 밖(`jit_regdisp.inc`)에 있다 — 여기서는 «고정 매핑의 사실» 만
 *   적는다: 슬롯 s 의 집 = {RAX,RCX,RDX,RBX,R12,R13,R14,R15}[s], 파일 변위 = 8·s (`gpr[]` 가
 *   `jit_cpu_t` 의 맨 앞 — `jit_regdisp.inc` 가 단언한다). */
static inline void je_epilogue(jit_emit_t *e, UINT32 committed)
{
    je_exit_value(e, committed);                      /* mov esi, committed     */
    je_exit_to_c(e, (BOOLEAN)e->homes_live);          /* [reload-8] ; ret       */
}

/* CMOVcc hr_dst, hr_src  (0F 40+cc /r) — 32-bit.  Reads the host arithmetic
 * flags and does NOT modify them, so the block's live guest flags survive for a
 * following flags-merge.  cc is the x86 condition nibble (tttn): same encoding
 * as Jcc 70+cc / SETcc 90+cc — for the JIT, jcc_mn[]'s index IS this nibble. */
static inline void je_cmovcc(jit_emit_t *e, UINT8 cc, UINT8 hr_dst, UINT8 hr_src)
{ je_u8(e, 0x0F); je_u8(e, (UINT8)(0x40u + (cc & 0xFu))); je_modrm_rr(e, hr_dst, hr_src); }

/* ★§flags-resident — SETcc r8 (아무 레지스터나: 4..7 은 SPL..DIL 이라 REX 를 붙인다, 8..15 는 REX.B).
 * 호스트 산술 플래그를 읽기만 한다. */
static inline void je_setcc_rx(jit_emit_t *e, UINT8 cc, UINT8 hr)
{
    if (hr >= 4u) je_u8(e, (UINT8)(0x40u | ((hr & 8u) ? 1u : 0u)));
    je_u8(e, 0x0F); je_u8(e, (UINT8)(0x90u + (cc & 0xFu)));
    je_u8(e, (UINT8)(0xC0u | (hr & 7u)));
}
/* ★MOVZX/MOVSX r32, r8 with the byte rule applied **only when needed by REX.R/B**: the
 *   dst is not a byte register, so `je_rex_b`'s «4..7 needs REX» must not fire for it, and the
 *   src placeholder is a low byte (≤3) so REX is never needed for it either.  With no REX, a
 *   patched src 4..7 stays AH..BH — exactly the guest byte.  dst must be < 8 (RSI 등 스크래치). */
static inline void je_movx_rr_lo8(jit_emit_t *e, UINT8 hr_dst, UINT8 hr_src8, UINT8 dstw, BOOLEAN sign)
{
    if (dstw == 2) je_u8(e, 0x66);
    je_u8(e, 0x0F); je_u8(e, sign ? 0xBE : 0xB6);
    je_modrm_rr(e, hr_dst, hr_src8);
}

/* movabs hr, imm64 */
/* mov r64, qword [abs32] — 플래그 불변 (§tlb-ctx: 지금 벌의 표 주소 `g_tlb_base` 를 읽는다) */
static inline void je_load_abs64(jit_emit_t *e, UINT8 hr, UINT64 addr)
{ je_u8(e, (UINT8)(0x48u | (((hr >> 3) & 1u) << 2))); je_u8(e, 0x8B); je_u8(e, (UINT8)(((hr & 7u) << 3) | 0x04u)); je_u8(e, 0x25); je_u32(e, (UINT32)addr); }
static inline void je_movabs(jit_emit_t *e, UINT8 hr, UINT64 imm)
{
  je_u8(e, (UINT8)(0x48u | ((hr >> 3) & 1u)));        /* REX.W (+REX.B for r8-r15; hr<8: 0x48) */
  je_u8(e, (UINT8)(0xB8u + (hr & 7u)));
  je_u32(e, (UINT32)imm); je_u32(e, (UINT32)(imm >> 32)); }
/* mov hr_dst, hr_src  (64-bit) */
static inline void je_mov_rr64(jit_emit_t *e, UINT8 hr_dst, UINT8 hr_src)
{ je_rex(e, 1, hr_src, hr_dst);   /* reg=src · rm=dst (0x89 는 «rm ← reg») */
  je_u8(e, 0x89); je_modrm_rr(e, hr_src, hr_dst); }
/* mov hr_dst, [hr_base]  (disp0) at width w (zero-ext for w=4) */
static inline void je_load_base0(jit_emit_t *e, UINT8 hr_dst, UINT8 w, UINT8 hr_base)
{
    if (w == 2) je_u8(e, 0x66);
    /* ★★REX 를 «안 내고» 있었다 — 이 파일이 이미 세 번 물린 그 부류다:
     *   · `w == 8` 이면 REX.W 가 없어 **32 비트만** 실린다.  먼 포인터(6 바이트)를
     *     스크래치에서 8 로 되읽는 자리에서 처음 밟혔다 (2026-09-06) — 선택자가
     *     통째로 사라진다.
     *   · 레지스터 8..15 는 하위 3 비트로 접힌다.
     *   · 바이트 폭에서 4..7 은 REX 가 «없으면» AH/CH/DH/BH 다.
     *   `je_rex_b` 가 그 셋을 한 벌로 진다. */
    je_rex_b(e, w, hr_dst, hr_base);
    je_u8(e, w == 1 ? 0x8A : 0x8B);
    je_mem(e, hr_dst, hr_base, JR_NONE, 0, 0, 0);   /* mod00 — RBP/R13·RSP/R12 특례는 je_mem 이 */
}

/* End-of-instruction bail for a DEFERRED self-modifying-store hit (mem XCHG): the
 * store already committed and the instruction has since finished ALL its effects,
 * so bailing here makes the run loop's cum[done+1] resume point exactly right.
 * The CMP clobbers host flags, so a live guest-flag set must be merged BEFORE it —
 * the caller does that and clears flags_live. */
static inline void je_bail_if_selfmod(jit_emit_t *e, UINT32 committed, UINT64 flag_addr)
{
    /* ★집이 살아 있으면 주소 스크래치는 RSI (RAX 는 EAX 의 집).  비트 0 이면 종전 바이트. */
    UINT8 r = e->homes_live ? JR_RSI : JR_RAX;
    je_movabs(e, r, flag_addr);                       /* r = &g_selfmod_hit     */
    je_u8(e, 0x80); je_u8(e, (UINT8)(0x38u | (r & 7u))); je_u8(e, 0x00);   /* cmp byte [r], 0 */
    je_u8(e, 0x74);                                   /* je over (patched)      */
    UINT32 dpos = e->len; je_u8(e, 0);
    je_exit_value(e, committed);                      /* mov esi, committed     */
    je_exit_to_c(e, (BOOLEAN)e->homes_live);          /* [reload-8] ; ret       */
    if (!e->overflow) e->buf[dpos] = (UINT8)(e->len - (dpos + 1));
}
/* 같은 이탈의 «플래그가 산» 판 — 호스트 EFLAGS 가 게스트 산술 플래그인 자리(calc 의 잔류 방출 끝)에서 묻는다.  물음이
 *   플래그를 안 건드린다 (`jrcxz` — RCX 는 ECX 의 집이라 스택에 잠깐).  나가는 팔은
 *   플래그를 파일로 합친 뒤 `k` 로 나간다 (C 가 표식을 보고 rip 을 k+1 로). */
static inline void je_bail_if_selfmod_live(jit_emit_t *e, UINT32 committed, UINT64 flag_addr, INT8 rflags_disp)
{
    je_u8(e, 0x51);                                   /* push rcx               */
    je_movabs(e, JR_RCX, flag_addr);                  /* rcx = &g_selfmod_hit   */
    je_u8(e, 0x0F); je_u8(e, 0xB6); je_u8(e, 0x09);   /* movzx ecx, byte [rcx]  */
    je_u8(e, 0xE3);                                   /* jrcxz miss (patched)   */
    UINT32 dpos = e->len; je_u8(e, 0);
    je_u8(e, 0x59);                                   /* pop rcx                */
    je_flags_merge(e, rflags_disp);                   /* 명령 경계 — 호스트 플래그가 게스트 플래그다 */
    je_exit_value(e, committed);                      /* mov esi, committed     */
    je_exit_to_c(e, (BOOLEAN)e->homes_live);
    if (!e->overflow) {
        if (e->len - (dpos + 1) > 127u) e->overflow = 1;
        else e->buf[dpos] = (UINT8)(e->len - (dpos + 1));
    }
    je_u8(e, 0x59);                                   /* miss: pop rcx          */
}
/* call hr  (FF /2) */
/* ★r8~r15 는 REX.B — 없으면 번호가 «조용히 접혀» `call r11` 이 `call rbx` 가 된다 (2026-09-21 §proc 셸에서 물렸다:
 *   RBX = 게스트 EBX 의 집 = 0 → rip 0 크래시).  [[project_jit_encoder_silently_folds_r8]] 의 그 부류. */
static inline void je_call_reg(jit_emit_t *e, UINT8 hr)
{ if (hr >= 8u) je_u8(e, 0x41); je_u8(e, 0xFF); je_modrm_ext(e, 2, (UINT8)(hr & 7u)); }

/* Host-stack scratch for passing oversized (>16B) struct args by value (SysV
 * MEMORY class — the orthodox "args spill to the stack" path).  n is a multiple
 * of 16 (<=127) so rsp stays 16-aligned across the CALL. */
static inline void je_sub_rsp(jit_emit_t *e, UINT8 n)
{ je_u8(e, 0x48); je_u8(e, 0x83); je_u8(e, 0xEC); je_u8(e, n); }   /* sub rsp, imm8 */
static inline void je_add_rsp(jit_emit_t *e, UINT8 n)
{ je_u8(e, 0x48); je_u8(e, 0x83); je_u8(e, 0xC4); je_u8(e, n); }   /* add rsp, imm8 */

/* push/pop 레지스터 하나.  ★r8~r15 는 REX.B(0x41)가 필요하다 — 없으면 조용히
 * 하위 레지스터로 접힌다 (`je_rex` 머리말의 그 부류). */
static inline void je_push_reg(jit_emit_t *e, UINT8 hr)
{ if (hr & 8u) je_u8(e, 0x41u); je_u8(e, (UINT8)(0x50u + (hr & 7u))); }
static inline void je_pop_reg(jit_emit_t *e, UINT8 hr)
{ if (hr & 8u) je_u8(e, 0x41u); je_u8(e, (UINT8)(0x58u + (hr & 7u))); }


/* ---- softmmu fast-path forms (inline) ------------------------------------- *
 * Generalized addressing: an arbitrary base register + signed disp (auto
 * disp8/disp32), [base+index] (SIB scale 1), shifts, 64-bit add, and forward
 * jcc/jmp with patch — the building blocks for the inlined TLB fast path.
 * ★★base/index 는 **어느 레지스터든** 옳다.  잔류 풀(R12~R15·RBP,
 *   docs/cpu/dsl/DESIGN-RESIDENCY.md §1)이 EA `lea` 의 base/index 자리에 오므로
 *   특례를 인코더가 진다:
 *     · base&7==4 (RSP/R12) → SIB 강제        · base&7==5 (RBP/R13) → mod≠00 (disp8=0)
 *     · index 는 REX.X                        · index==RSP 는 불가 (SIB 규칙)
 *   ★기존 호출처(base<8·RBP 아님)의 바이트는 **하나도 안 변한다** — 특례 가지는
 *   그 레지스터가 올 때만 탄다.  정본 = `je_mem` 하나, 나머지는 그 위의 형태들. */

/* ★lea dst32, [base + index*2^scale + disp] — 32 비트(REX.W 없음): 게스트 EA 는 32 비트라
 * 결과가 잘리고 상위 절반은 0 이 된다.  플래그를 안 건드린다.  `fixed` 는 `je_mem` 의 그것
 * — 잔류 EA 는 fixed=1 로 낸다 (base/index 가 구멍). */
static inline void je_lea32(jit_emit_t *e, UINT8 dst, UINT8 base, UINT8 index,
                            UINT8 scale, int disp, int fixed)
{
    je_rex_x(e, 4u, dst, index, base);
    je_u8(e, 0x8D);
    je_mem(e, dst, base, index, scale, disp, fixed);
}

/* ★§flags-resident — `add r, imm` 의 플래그 중립 판: lea dst(w), [base + disp].  w=2 는 0x66 — 16 비트 LEA 는
 * 하위 16 만 쓰고 상위를 보존한다 (= `add r16` 의 결과).  w=4 는 상위 0 (= `add r32`), w=8 은 REX.W. */
static inline void je_lea_w(jit_emit_t *e, UINT8 w, UINT8 dst, UINT8 base, int disp)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_x(e, w == 8 ? 8u : 4u, dst, JR_NONE, base);
    je_u8(e, 0x8D);
    je_mem(e, dst, base, JR_NONE, 0u, disp, 0);
}

/* ModRM [base + disp], picking mod=01 (disp8) or mod=10 (disp32).
 * ★base&7==4 (RSP/R12) 면 SIB 가 따라간다 — 없으면 «조용히» [rsp+…] 가 SIB 없는
 *   다른 명령이 된다 (정확히는 다음 바이트를 SIB 로 먹는다). */
static inline void je_modrm_d(jit_emit_t *e, UINT8 reg, UINT8 base, int disp)
{
    UINT8 sib = (UINT8)((base & 7u) == 4u);
    if (disp >= -128 && disp <= 127) {
        je_u8(e, (UINT8)(0x40u | ((reg & 7u) << 3) | (base & 7u)));
        if (sib) je_u8(e, 0x24);
        je_u8(e, (UINT8)disp);
    } else {
        je_u8(e, (UINT8)(0x80u | ((reg & 7u) << 3) | (base & 7u)));
        if (sib) je_u8(e, 0x24);
        je_u32(e, (UINT32)disp);
    }
}
/* call qword [base + disp]  (FF /2, 메모리 간접) — §res-slow-stub 의 자리: 블록이 위치 무관이라
 * 스텁을 `call rel32` 로 못 짚고, `jit_vcpu_t` 의 표를 `[rbp+disp32]` 로 짚는다 (6 B, base ≥ 8 이면 REX.B 로 7 B). */
static inline void je_call_mem_d(jit_emit_t *e, UINT8 base, int disp)
{ if (base >= 8u) je_u8(e, 0x41); je_u8(e, 0xFF); je_modrm_d(e, 2, base, disp); }
/* ★★**64 비트** LEA — 32 비트 LEA 는 상위 절반을 0 으로 지운다.  호스트 «포인터» 를 만들 때 그걸 쓰면
 * 조용히 남의 주소가 된다 — 실측: «런» 의 토큰 포인터가 그렇게 잘려 세그폴트했다.
 * ∴ 쓰임이 다르면 함수가 다르다. */
static inline void je_lea_d64(jit_emit_t *e, UINT8 hr_dst, UINT8 hr_base, int disp)
{
    je_rex(e, 1, hr_dst, hr_base);
    je_u8(e, 0x8D);
    je_modrm_d(e, hr_dst, hr_base, disp);
}

/* mov hr, [base + disp]  at width w (1/2/4/8; 4 zero-extends, 8 = REX.W). */
static inline void je_load_d(jit_emit_t *e, UINT8 hr, UINT8 w, UINT8 base, int disp)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_b(e, w, hr, base);
    je_u8(e, w == 1 ? 0x8A : 0x8B);
    je_modrm_d(e, hr, base, disp);
}
/* mov [base + disp], hr  at width w (1/2/4/8) — the STORE mirror of je_load_d.
 * Writes a guest CPU-struct field at a large (disp32) offset — e.g. the segment
 * cache c->seg[] entries, which sit beyond the disp8 range of the c base reg
 * (JR_BASE).  je_modrm_d selects disp8/disp32 by magnitude. */
static inline void je_store_d(jit_emit_t *e, UINT8 hr, UINT8 w, UINT8 base, int disp)
{
    if (w == 2) je_u8(e, 0x66);
    /* ★★REX 를 «직접» 굽고 있었다 (`w == 8` 이면 0x48 하나) — 짝인 `je_load_d` 는
     *   `je_rex_b` 를 지나는데 이쪽만 안 지났다.  그래서 `hr` 이나 `base` 가
     *   r8~r15 면 그 비트가 **조용히 잘려** 다른 레지스터로 나간다: 이 파일이
     *   이미 세 번 물린 그 부류다 (`je_rex` 의 주석 · `je_load_base0` 의 주석).
     * ★오늘 호출처는 전부 `hr < 8` · `base < 8` 이고 `w == 1` 은 RAX 하나뿐이라
     *   `je_rex_b` 로 바꿔도 나가는 바이트가 «하나도» 안 변한다 — 늘어나는 것은
     *   여태 못 내던 REX 뿐이다.  DSL 지역 값이 R8~R11 에 살므로(`calc.py`
     *   §VAR_REGS) vcpu 로컬 칸으로 내보내는 저장이 곧 그 첫 소비자가 된다. */
    je_rex_b(e, w, hr, base);
    je_u8(e, w == 1 ? 0x88 : 0x89);
    je_modrm_d(e, hr, base, disp);
}
/* ★변위를 «언제나 disp32» 로 굽는 **적재** — `je_store_d32` 의 짝. */
static inline void je_load_d32(jit_emit_t *e, UINT8 hr, UINT8 w, UINT8 base, int disp)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_b(e, w, hr, base);
    je_u8(e, w == 1 ? 0x8A : 0x8B);
    je_u8(e, (UINT8)(0x80u | ((hr & 7u) << 3) | (base & 7u)));
    if ((base & 7u) == 4u) je_u8(e, 0x24);                  /* RSP/R12 base → SIB */
    je_u32(e, (UINT32)disp);
}
/* ★★변위를 «언제나 disp32» 로 굽는 저장 — 자리가 **구멍** 인 접근에 쓴다.
 *
 * `je_modrm_d` 는 크기를 보고 disp8/disp32 를 고른다.  자리 값에 따라 그 선택이
 * 갈리면 **방출 모양이 값에 달린다**.  그리고 disp8 로 굳으면
 * 채우기가 한 바이트를 쓰는데 그 바이트가 «부호 있는» 값이라 +128 이상이 음수로
 * 감긴다 — 세그먼트 캐시(+80..168)가 정확히 그 범위다.
 * ∴ 폭을 못박는다.  upper 세 바이트는 0 으로 구워지고 채우기가 low 만 덮는다. */
static inline void je_store_d32(jit_emit_t *e, UINT8 hr, UINT8 w, UINT8 base, int disp)
{
    if (w == 2) je_u8(e, 0x66);
    /* ★★REX 를 «지난다» (2026-09-16) — `w == 8` 이면 0x48 하나만 내던 판이라 `hr`/`base` 가 R8~R15 면
     *   그 비트가 조용히 잘려 **다른 레지스터**로 나갔다 (짝인 `je_load_d32` 는 이미 `je_rex_b`).
     *   실측: 잔류 세그먼트 적재 사본이 `mov [rbp+seg], r11` 을 내려다 **RBX(EBX 의 집)** 를 썼다 —
     *   기술자 캐시가 쓰레기가 되어 SeaBIOS 가 `rep movsb` 에서 맴돌았다.
     *   ([[project_jit_encoder_silently_folds_r8]] 아홉째.)  종전 호출처는 전부 hr·base < 8 이라 바이트 불변. */
    je_rex_b(e, w, hr, base);
    je_u8(e, w == 1 ? 0x88 : 0x89);
    je_u8(e, (UINT8)(0x80u | ((hr & 7u) << 3) | (base & 7u)));
    if ((base & 7u) == 4u) je_u8(e, 0x24);                  /* RSP/R12 base → SIB */
    je_u32(e, (UINT32)disp);
}
/* mov [base + disp], imm  at width w — the disp32-capable twin of je_store_imm.
 * ★`jit_cpu_t` 의 뒤쪽 필드(int_shadow 등)는 disp8 밖이라 이쪽을 써야 한다. */
static inline void je_store_imm_d(jit_emit_t *e, UINT8 w, UINT8 base, int disp, UINT32 imm)
{
    if (w == 1) { je_u8(e, 0xC6); je_modrm_d(e, 0, base, disp); je_u8(e, (UINT8)imm); return; }
    if (w == 2) { je_u8(e, 0x66); je_u8(e, 0xC7); je_modrm_d(e, 0, base, disp);
                  je_u16(e, (UINT16)imm); return; }
    je_u8(e, 0xC7); je_modrm_d(e, 0, base, disp); je_u32(e, imm);           /* low 32 */
    je_u8(e, 0xC7); je_modrm_d(e, 0, base, disp + 4); je_u32(e, 0);         /* high 32 zero */
}

/* movzx hr32, byte [base + disp]  (0F B6 /r) — zero-extends a guest byte field
 * into a full 32-bit host reg.  Avoids the no-REX 8-bit encoding hazard where a
 * byte mov/test with reg field 6/7 would hit DH/BH (clobbering RDX/RBX) instead
 * of SIL/DIL; the source is memory and the dest is a 32-bit reg, so any hr works. */
/* ★★REX 를 «지난다» (2026-09-09) — 여태 이 둘은 REX 를 **한 바이트도 안 냈다**.
 * 그래서 `hr`/`base` 가 R8~R15 면 그 비트가 조용히 잘려 **다른 레지스터**로 나간다:
 * `je_store_d`·`je_alu_rm` 이 물었던 그 부류이고([[project_jit_encoder_silently_folds_r8]]),
 * 여기가 여덟째다 — 실측으로 «런» 의 `want`(R8) 적재가 `movzx eax` 로 나갔다.
 * ★오늘 호출처는 전부 `hr < 8` · `base < 8` 이라 **나가는 바이트가 안 변한다**;
 *   늘어나는 것은 여태 못 내던 REX 뿐이다. */
static inline void je_loadzx8(jit_emit_t *e, UINT8 hr, UINT8 base, int disp)
{ je_rex_b(e, 4u, hr, base); je_u8(e, 0x0F); je_u8(e, 0xB6); je_modrm_d(e, hr, base, disp); }
/* movzx hr32, word [base + disp]  (0F B7 /r) — the 16-bit twin of je_loadzx8.
 * A plain 16-bit `mov` would leave the register's upper half stale, so any
 * 32-bit AND/CMP on a guest UINT16 field (vm_seg_t.attrib) must zero-extend. */
static inline void je_loadzx16(jit_emit_t *e, UINT8 hr, UINT8 base, int disp)
{ je_rex_b(e, 4u, hr, base); je_u8(e, 0x0F); je_u8(e, 0xB7); je_modrm_d(e, hr, base, disp); }
/* mov hr, [base + index*1]  at width w (SIB scale 0). */
static inline void je_load_idx(jit_emit_t *e, UINT8 hr, UINT8 w, UINT8 base, UINT8 index)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_x(e, w, hr, index, base);                         /* ★R8+·REX.X — 전엔 W 만 냈다 */
    je_u8(e, w == 1 ? 0x8A : 0x8B);
    je_mem(e, hr, base, index, 0, 0, 0);                     /* mod00 SIB (RBP/R13 base 는 mod01) */
}
/* ★★lea hr, [base + index] — **64 비트**(REX.W).  §store-native 의 마지막 한 줄이
 * «값을 옮기는» 것이라면 이것은 그 자리에서 **주소만** 낸다: TLB 가 준 호스트 페이지
 * 포인터와 페이지 오프셋을 더해 호스트 주소를 만든다 (X4 — x87 mem-form 이 그 주소를
 * 자기 피연산자로 쓴다).  index 는 페이지 오프셋이라 scale 0.
 * ★호스트 포인터에는 REX.W 없는 LEA 를 쓰면 안 된다 (`je_lea_d64` 머리말과 같은 자리).
 * ★R8+ 도 온다 — `je_rex_x` 가 R/X/B 를 낸다. */
static inline void je_lea_idx64(jit_emit_t *e, UINT8 hr, UINT8 base, UINT8 index)
{
    je_rex_x(e, 8u, hr, index, base);                        /* REX.W (+R/X/B) */
    je_u8(e, 0x8D);
    je_mem(e, hr, base, index, 0, 0, 0);
}

/* mov [base + index], hr  — the store twin of je_load_idx (w = 1/2/4/8).
 * §store-native 의 마지막 한 줄이 이것이다: TLB 가 준 호스트 포인터에 값을 그대로
 * 놓는다.  index 는 페이지 오프셋이라 scale 0. */
static inline void je_store_idx(jit_emit_t *e, UINT8 hr, UINT8 w, UINT8 base, UINT8 index)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_x(e, w, hr, index, base);                         /* ★R8+·REX.X — 전엔 W 만 냈다 */
    je_u8(e, w == 1 ? 0x88 : 0x89);
    je_mem(e, hr, base, index, 0, 0, 0);
}
/* ── 비트 하나 (BT/BTS/BTR/BTC) — 레지스터 형태 ────────────────────────────
 *   0F A3/AB/B3/BB /r  = BT/BTS/BTR/BTC  r/m, r      (비트 번호가 레지스터)
 *   0F BA /4../7  ib   = 〃                r/m, imm8  (비트 번호가 즉치)
 * ★폭 2 는 0x66 접두사.  x86 의 비트 번호는 자리 폭으로 마스킹된다(레지스터 형태). */
/* ★★이 둘이 **`je_rex` 를 안 지나고 있었다** (2026-09-09) — 이 파일이 위에서 두 번
 * 못박은 불변식(「모든 인코더가 `je_rex` 를 지난다」)의 예외였다.  L2 레인이 언제나
 * `JR_RAX`/`JR_RCX` 로만 불러서 **안 드러났다**: `R8`~`R11` 을 주면 조용히 `RAX` 로
 * 접힌다.  calc 레인은 지역 값을 `R8`~`R11` 에 앉히므로 그 순간 밟는다.
 * ★`ri` 폼의 reg 자리는 «확장 번호»(/4../7)라 REX.R 이 아니다 — 0 을 넘긴다
 *   (`je_shift_ri` 와 같은 규칙). */
static inline void je_bit_rr(jit_emit_t *e, UINT8 op2, UINT32 w, UINT8 hr_dst, UINT8 hr_idx)
{ if (w == 2) je_u8(e, 0x66); je_rex_b(e, (UINT8)w, hr_idx, hr_dst);
  je_u8(e, 0x0F); je_u8(e, op2); je_modrm_rr(e, hr_idx, hr_dst); }
static inline void je_bit_ri(jit_emit_t *e, UINT8 sub, UINT32 w, UINT8 hr_dst, UINT8 imm)
{ if (w == 2) je_u8(e, 0x66); je_rex_b(e, (UINT8)w, 0, hr_dst);
  je_u8(e, 0x0F); je_u8(e, 0xBA);
  je_modrm_ext(e, sub, hr_dst); je_u8(e, imm); }

/* ── BSF/BSR r, r — 0F BC/BD /r .  reg=목적지 · rm=원천.  ZF ← (src==0).
 * ★원천이 0 일 때 목적지는 SDM 상 «미정의» 다 — 호출처가 `cmovnz` 로 못박는다
 *   (`je_cmovcc_w`).  REX 는 r8+ 를 양쪽 다 받는다 (`je_imul_rr` 와 같은 모양). */
static inline void je_bscan_rr(jit_emit_t *e, UINT8 op2, UINT32 w, UINT8 hr_dst, UINT8 hr_src)
{ if (w == 2) je_u8(e, 0x66); je_rex(e, 0, hr_dst, hr_src);
  je_u8(e, 0x0F); je_u8(e, op2); je_modrm_rr(e, hr_dst, hr_src); }
/* CMOVcc r, r at width 2·4 — 0F 40+cc /r.  ★`je_cmovcc` 는 32 비트·REX 없음이라
 * r8+ 가 조용히 접힌다 ([[project_jit_encoder_silently_folds_r8]]) — 이 판은 폭과
 * REX 를 다 낸다.  플래그를 «안» 건드린다. */
static inline void je_cmovcc_w(jit_emit_t *e, UINT8 cc, UINT32 w, UINT8 hr_dst, UINT8 hr_src)
{ if (w == 2) je_u8(e, 0x66); je_rex(e, 0, hr_dst, hr_src);
  je_u8(e, 0x0F); je_u8(e, (UINT8)(0x40u + (cc & 0xFu))); je_modrm_rr(e, hr_dst, hr_src); }

/* shr/shl hr, imm8  (C1 /5, /4) — 32-bit. */
static inline void je_shr_imm(jit_emit_t *e, UINT8 hr, UINT8 imm)
{ je_u8(e, 0xC1); je_modrm_ext(e, 5, hr); je_u8(e, imm); }
static inline void je_shl_imm(jit_emit_t *e, UINT8 hr, UINT8 imm)
{ je_u8(e, 0xC1); je_modrm_ext(e, 4, hr); je_u8(e, imm); }
/* add hr_dst, hr_src  (64-bit, 48 01 /r). */
static inline void je_add_rr64(jit_emit_t *e, UINT8 hr_dst, UINT8 hr_src)
{ je_u8(e, 0x48); je_u8(e, 0x01); je_modrm_rr(e, hr_src, hr_dst); }
/* mov hr_dst, hr_src  (32-bit, 89 /r). */
static inline void je_mov_rr32(jit_emit_t *e, UINT8 hr_dst, UINT8 hr_src)
{ je_u8(e, 0x89); je_modrm_rr(e, hr_src, hr_dst); }
/* ★mov hr_dst, hr_src at width w (1/2/4).  `89 /r`(w≥2) · `88 /r`(w=1): rm=dst, reg=src.
 *   REX 는 `je_rex_b` — w=1 이면 4..7 이 SPL.. 이 되므로 낮은 바이트 자리표시자(≤3)로 굽는다 (§4-a″). */
static inline void je_mov_rr_w(jit_emit_t *e, UINT8 w, UINT8 hr_dst, UINT8 hr_src)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_b(e, w, hr_src, hr_dst);
    je_u8(e, w == 1 ? 0x88 : 0x89);
    je_modrm_rr(e, hr_src, hr_dst);
}
/* mov hr, imm at width w: `B8+r imm32` · `66 B8+r imm16` · `B0+r imm8`.  즉치가 마지막 필드다 (`decl_imm` 의 전제). */
static inline void je_mov_imm_w(jit_emit_t *e, UINT8 w, UINT8 hr, UINT32 imm)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_b(e, w, 0, hr);                    /* REX.B (r8+) · w=1 의 4..7 은 자리표시자가 아니다 */
    je_u8(e, (UINT8)((w == 1 ? 0xB0u : 0xB8u) + (hr & 7u)));
    if (w == 1)      je_u8(e, (UINT8)imm);
    else if (w == 2) je_u16(e, (UINT16)imm);
    else             je_u32(e, imm);
}
/* ══ ★«[rsi]» 메모리 피연산자 폼 (docs/cpu/dsl/DESIGN-RESIDENCY.md §3-a) ═══════════
 *
 * 잔류 접근의 앞 구멍이 RSI 에 호스트 포인터(느린 길: &scratch)를 두면, 본문은 그
 * 자리를 **메모리 피연산자로 직접** 쓴다 — `op R?,[rsi]` · `op [rsi],R?` · `op [rsi],imm`.
 * ModRM 은 mod=00 rm=110 (= [rsi], SIB 없음·변위 없음) 하나다.
 * ★REX: 레지스터 자리(`hr`)만 본다 — base 가 RSI 라 REX.B 는 없고, w=1 이라도 rm 이
 *   메모리라 «4..7 은 REX 가 필요하다» 규칙이 rm 쪽에는 안 선다 (`je_rex_b(w, hr, 0)`).
 */
/* ★§win-frag — «앞 구멍 바로 뒤 첫 접근» 의 사실을 방출 시점에 적는다 (proc 굽기가 `wfa_slot` 을 걸어 둔다 · 레시피 0·9 —
 *   jem 꼴의 재료 레코드도 같은 부호를 쓴다).
 *   wfa: 폭(0..3) · 읽음 · 씀 · x87(그 명령이 자기 폭을 정한다) · 값 레지스터가 스크래치(RDI·R11·RSI·RSP — 자리 판정의 devx 가 깬다).
 *   wfl: 명령 길이(0..3, 창 판이면 gs 포함) · 목적 레지스터(4..5: 0 그 밖 · 1 RSI · 2 R11 · 3 RDI).
 *   ★창 판의 앞 구멍은 이 사실로 «탐침 생략» 을 고르고, 자리 바이트(자리 nop8 의 SIB·disp 첫 바이트)에 실어 자리 패치가 해독 없이 읽는다. */
#define JE_WFA_RD     0x10u
#define JE_WFA_WR     0x20u
#define JE_WFA_SELF   0x40u
#define JE_WFA_REGBAD 0x80u
static inline UINT8 je_wfl_dst(UINT8 r) { return (UINT8)(r == JR_RSI ? 1u : r == JR_R11 ? 2u : r == JR_RDI ? 3u : 0u); }
static inline void je_m0_begin(jit_emit_t *e, UINT8 w, UINT8 kind, UINT8 rd, UINT8 dst)
{
    const BOOLEAN bad = (rd == JR_RDI || rd == JR_R11 || rd == JR_RSI || rd == JR_RSP);
    if (e->wfa_slot && e->len == e->wfa_at) {
        *e->wfa_slot = (UINT8)((w & 0xFu) | kind | (bad ? JE_WFA_REGBAD : 0u));
        e->wfa_dst = je_wfl_dst(dst); e->wfa_pend = 1u;
    }
}
static inline void je_m0_end(jit_emit_t *e)
{
    if (e->wfa_pend) { *e->wfl_slot = (UINT8)(((e->len - e->wfa_at) & 0xFu) | (e->wfa_dst << 4)); e->wfa_pend = 0u; }
    e->wfa_slot = (UINT8 *)0;
}
/* x87 mem 폼의 재료 머리 표식 (proc 굽기 — dslc 산출물) — 바이트를 안 낸다 (게스트 두 바이트는 방출 함수가 `je_u8` 로).
 *   폭과 방향은 그 옵코드가 정한다 (놓기의 해결자가 정본 표로 안다). */
static inline void je_x87_m0(jit_emit_t *e)
{
    if (e->wfa_slot && e->len == e->wfa_at) *e->wfa_slot = (UINT8)JE_WFA_SELF;
    e->wfa_slot = (UINT8 *)0;
}
static inline void je_modrm_m0r(jit_emit_t *e, UINT8 reg)
{
  je_u8(e, (UINT8)(((reg & 7u) << 3) | 6u)); }
static inline void je_modrm_m0x(jit_emit_t *e, UINT8 digit)
{
  je_u8(e, (UINT8)(((digit & 7u) << 3) | 6u)); }
static inline void je_imm_w(jit_emit_t *e, UINT8 w, UINT32 imm)
{ if (w == 1) je_u8(e, (UINT8)imm); else if (w == 2) je_u16(e, (UINT16)imm); else je_u32(e, imm); }

/* ★XCHG r, r (86/87 /r): reg=a · rm=b, 둘 다 읽고 쓴다.  잔류 사본의 `xchg` 가
 *   한 명령이 된다 (원본은 적재 둘 + 저장 둘).  w=1 자리표시자는 낮은 바이트(REX 없음). */
static inline void je_xchg_rr_w(jit_emit_t *e, UINT8 w, UINT8 a, UINT8 b)
{ if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, a, b);
  je_u8(e, w == 1 ? 0x86 : 0x87); je_modrm_rr(e, a, b); }

static inline void je_alu_m0r(jit_emit_t *e, UINT8 idx, UINT8 w, UINT8 hr)
{ je_m0_begin(e, w, (UINT8)(idx == 7u ? JE_WFA_RD : JE_WFA_RD | JE_WFA_WR), hr, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, hr, 0);
  je_u8(e, (UINT8)(idx * 8u + (w == 1 ? 0u : 1u))); je_modrm_m0r(e, hr); je_m0_end(e); }
/* MOV hr, [rsi]  ·  MOV [rsi], hr  ·  MOV [rsi], imm */
static inline void je_mov_rm0(jit_emit_t *e, UINT8 w, UINT8 hr)
{ je_m0_begin(e, w, JE_WFA_RD, JR_NONE, hr); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, hr, 0);
  je_u8(e, w == 1 ? 0x8A : 0x8B); je_modrm_m0r(e, hr); je_m0_end(e); }
static inline void je_mov_m0r(jit_emit_t *e, UINT8 w, UINT8 hr)
{ je_m0_begin(e, w, JE_WFA_WR, hr, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, hr, 0);
  je_u8(e, w == 1 ? 0x88 : 0x89); je_modrm_m0r(e, hr); je_m0_end(e); }
static inline void je_mov_m0i(jit_emit_t *e, UINT8 w, UINT32 imm)
{ je_m0_begin(e, w, JE_WFA_WR, JR_NONE, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, 0, 0);
  je_u8(e, w == 1 ? 0xC6 : 0xC7); je_modrm_m0x(e, 0); je_imm_w(e, w, imm); je_m0_end(e); }
/* INC/DEC/NOT/NEG [rsi]  ·  MUL/IMUL/DIV/IDIV [rsi] (/sub) */
static inline void je_inc_m0(jit_emit_t *e, UINT8 w)
{ je_m0_begin(e, w, JE_WFA_RD|JE_WFA_WR, JR_NONE, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, 0, 0); je_u8(e, w == 1 ? 0xFE : 0xFF); je_modrm_m0x(e, 0); je_m0_end(e); }
static inline void je_dec_m0(jit_emit_t *e, UINT8 w)
{ je_m0_begin(e, w, JE_WFA_RD|JE_WFA_WR, JR_NONE, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, 0, 0); je_u8(e, w == 1 ? 0xFE : 0xFF); je_modrm_m0x(e, 1); je_m0_end(e); }
static inline void je_not_m0(jit_emit_t *e, UINT8 w)
{ je_m0_begin(e, w, JE_WFA_RD|JE_WFA_WR, JR_NONE, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, 0, 0); je_u8(e, w == 1 ? 0xF6 : 0xF7); je_modrm_m0x(e, 2); je_m0_end(e); }
static inline void je_neg_m0(jit_emit_t *e, UINT8 w)
{ je_m0_begin(e, w, JE_WFA_RD|JE_WFA_WR, JR_NONE, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, 0, 0); je_u8(e, w == 1 ? 0xF6 : 0xF7); je_modrm_m0x(e, 3); je_m0_end(e); }
static inline void je_muldiv_m0(jit_emit_t *e, UINT8 sub, UINT8 w)
{ je_m0_begin(e, w, JE_WFA_RD, JR_NONE, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, 0, 0); je_u8(e, w == 1 ? 0xF6 : 0xF7); je_modrm_m0x(e, sub); je_m0_end(e); }
/* 그룹 2 — SHL/… [rsi], imm8  ·  [rsi], CL */
static inline void je_shift_m0i(jit_emit_t *e, UINT8 sub, UINT8 w, UINT8 imm)
{ je_m0_begin(e, w, JE_WFA_RD|JE_WFA_WR, JR_NONE, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, 0, 0); je_u8(e, w == 1 ? 0xC0 : 0xC1); je_modrm_m0x(e, sub); je_u8(e, imm); je_m0_end(e); }
static inline void je_shift_m0cl(jit_emit_t *e, UINT8 sub, UINT8 w)
{ je_m0_begin(e, w, JE_WFA_RD|JE_WFA_WR, JR_NONE, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, 0, 0); je_u8(e, w == 1 ? 0xD2 : 0xD3); je_modrm_m0x(e, sub); je_m0_end(e); }
/* BT/BTS/BTR/BTC [rsi], imm8 (0F BA /4..7 ib) — 즉치는 자리 폭으로 마스킹된다 (레지스터 폼과 같다) */
static inline void je_bit_m0i(jit_emit_t *e, UINT8 sub, UINT8 w, UINT8 imm)
{ je_m0_begin(e, w, (UINT8)(sub == 4u ? JE_WFA_RD : JE_WFA_RD | JE_WFA_WR), JR_NONE, JR_NONE); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, 0, 0); je_u8(e, 0x0F); je_u8(e, 0xBA); je_modrm_m0x(e, sub); je_u8(e, imm); je_m0_end(e); }
/* MOVZX/MOVSX hr, [rsi]  ·  BSF/BSR hr, [rsi] */
static inline void je_movx_rm0(jit_emit_t *e, UINT8 hr, UINT8 srcw, UINT8 dstw, BOOLEAN sign)
{ je_m0_begin(e, srcw, JE_WFA_RD, JR_NONE, hr); if (dstw == 2) je_u8(e, 0x66); je_rex_b(e, dstw, hr, 0);
  je_u8(e, 0x0F); je_u8(e, sign ? (srcw == 1 ? 0xBE : 0xBF) : (srcw == 1 ? 0xB6 : 0xB7)); je_modrm_m0r(e, hr); je_m0_end(e); }
/* MOVZX hr32, word [rsi + disp] — 먼 포인터(m16:32)의 선택자 자리 (`[rsi]` 폼과 같은 게스트 자리) */
static inline void je_loadzx16_m0(jit_emit_t *e, UINT8 hr, int disp)
{ je_m0_begin(e, 2u, JE_WFA_RD, JR_NONE, hr); je_rex_b(e, 4u, hr, JR_RSI); je_u8(e, 0x0F); je_u8(e, 0xB7); je_modrm_d(e, hr, JR_RSI, disp); je_m0_end(e); }
static inline void je_bscan_rm0(jit_emit_t *e, UINT8 op2, UINT8 w, UINT8 hr)
{ je_m0_begin(e, w, JE_WFA_RD, JR_NONE, hr); if (w == 2) je_u8(e, 0x66); je_rex_b(e, w, hr, 0); je_u8(e, 0x0F); je_u8(e, op2); je_modrm_m0r(e, hr); je_m0_end(e); }

/* OP hr, [base + disp]  (idx = JALU_*, width w; the r,r/m direction). */
static inline void je_alu_rm(jit_emit_t *e, UINT8 idx, UINT8 w, UINT8 hr, UINT8 base, int disp)
{
    if (w == 2) je_u8(e, 0x66);
    je_rex_b(e, w, hr, base);   /* ★`je_store_d` 와 같은 구멍이었다 — 위 주석 참조 */
    je_u8(e, (UINT8)(idx * 8u + (w == 1 ? 2u : 3u)));
    je_modrm_d(e, hr, base, disp);
}

/* Forward jcc/jmp with a rel32 placeholder.  Returns the patch site (offset of
 * the rel32); fill it later with je_patch_fwd once the target is emitted. */
static inline UINT32 je_jcc_fwd(jit_emit_t *e, UINT8 cc)
{ je_u8(e, 0x0F); je_u8(e, (UINT8)(0x80u + (cc & 0xFu)));
  UINT32 site = e->len; je_u32(e, 0); return site; }
static inline UINT32 je_jmp_fwd(jit_emit_t *e)
{ je_u8(e, 0xE9); UINT32 site = e->len; je_u32(e, 0); return site; }

/* Patch a forward jump's rel32 to target the current emit cursor. */
static inline void je_patch_fwd(jit_emit_t *e, UINT32 site)
{
    if (site + 4u > e->len || site + 4u > e->cap) { e->overflow = 1; return; }
    int rel = (int)(e->len - (site + 4u));
    e->buf[site]     = (UINT8)rel;
    e->buf[site + 1] = (UINT8)(rel >> 8);
    e->buf[site + 2] = (UINT8)(rel >> 16);
    e->buf[site + 3] = (UINT8)(rel >> 24);
}
/* ── §irq-window — 「블록을 끊지 않고 인터럽트 창을 연다」의 **바이트 한 벌** ──────
 *
 * 초인종은 둘이고 **뜻이 다르다** (run.c §irq-doorbell, 2026-09-17 정리):
 *   · `__pic_irq_dirty` — **레벨** 「배달 못 한 IRQ 가 있다」.  서비스가 «적격일 때만» 소비하고
 *     IF=0/그림자면 그대로 둔다.  ∴ **적격 경계의 창**(IN/OUT · PAUSE · STI 그림자 끝)이 보는
 *     것은 이것 «하나» 다.
 *   · `g_jit_exit` — **엣지** 「지금 끊어라」(호스트 선점·spark·외부 요청).  서비스가 무조건
 *     소비한다.  ∴ 보는 자리는 **홉**(블록 끝 → 다음 블록, 오늘은 C 체인 루프)이다.  창이 이것을
 *     더 봐도 얻는 게 없다 — 창이 있는 블록은 곧 끝나고 홉이 어차피 본다.  (전에는 창이 둘을
 *     다 봤다 — 「홉의 검사를 창이 대신하는 자리가 있나」를 매번 따지게 만들던 잉여.)
 *   · DSL `again`(REP 되돌기)은 홉 없이 명령 머리로 되도니 **홉이면서 창** — 둘 다 본다.
 *     예외가 아니라 위 둘의 합이다.
 * ★쓰는 곳이 둘이라 여기 한 벌이다:
 *   · `jit.c` 의 `jit_emit_irq_window` — IN/OUT·PAUSE·그림자 뒤 (dirty 하나, 주소는 앱의 전역)
 *   · DSL `again` — 되돌기 «전» (exit + dirty, 주소는 `JSYM_ADDR`)
 * 그래서 「초인종 하나 = 프리미티브 하나」다 — 두 소비자가 같은 바이트를 굽고 다른 것은
 * 주소와 «몇 개를 묻나» 뿐이다.
 * ★호스트 플래그를 깬다 (`cmp`) — 부르기 «전» 에 잔류를 내려야 한다.  (플래그를 안 깨는
 *   판 = JRCXZ 는 ②로 — RCX 가 ECX 의 집이라 대피가 든다.)
 *
 * `je_doorbell_ask`    — 물음 하나.  울렸으면 뛰는 전방 jcc 자리를 돌려준다 (호출처가
 *                        «나가는 자리» 에 메운다).  안 울렸으면 떨어진다.
 * `je_irq_window_ring` — 나가는 자리의 몸: 초인종을 다시 세우고(`g_jit_exit` — 경계가
 *                        서비스하도록) 깨끗한 side-exit 표지(`g_jit_side_exit`)를 세운다.
 *                        에필로그(`epilogue(k)`)는 호출처가 잇는다. */
static inline UINT32 je_doorbell_ask(jit_emit_t *e, UINT64 a_bell)
{
    UINT8 r = e->homes_live ? JR_RSI : JR_RAX;        /* ★집이 살면 RSI (바이트는 비트 0 에서 종전) */
    je_movabs(e, r, a_bell);
    je_u8(e, 0x83); je_u8(e, (UINT8)(0x38u | (r & 7u))); je_u8(e, 0x00);   /* cmp dword [r], 0 */
    return je_jcc_fwd(e, 0x5);                        /* jne → 나간다 */
}
/* ── ★§doorbell-jrcxz — 「플래그를 안 깨는» 물음 (②, 사용자 제안 2026-09-17) ─────────
 *
 * x86 에서 플래그를 안 건드리는 조건 분기는 JRCXZ/JECXZ(와 LOOP)뿐이고 둘 다 RCX 를 본다.
 * 그런데 고정 매핑에서 **RCX 는 게스트 ECX 의 집**이라 «한 방» 이 안 되고 «집을 잠깐
 * 비키는» 셋이 든다:
 *     mov  esi, ecx            ; 집 대피 (집의 상위 32 는 0 — 32 비트 mov 로 족하다)
 *     movabs rcx, &bell
 *     mov  ecx, [rcx]          ; 0 확장 → rcx = 0/1
 *     jrcxz CONT               ; 플래그 불변 · rel8
 *   DO_EXIT:  mov ecx, esi     ; ★flush-8 이 RCX 를 파일에 «내리기 전에» 되돌린다 — 호출처가 잇는다
 *   CONT:     mov ecx, esi     ; 〃
 * 폴스루 5 명령·로드 1, 플래그 브래킷 0.  cmp 판(`je_doorbell_ask`)은 3 명령이지만 플래그가
 * 살아 있으면 앞의 flush 7 + 뒤 소비자의 `push/popfq` 4 가 붙는다.  ∴ **번역 시간에
 * `flags_live` 로 고른다** — 명령 경계에선 늘 살아 있어 이것이 보통이고, cmp 판은 명령 안에서 플래그를 내린 자리뿐.  값어치가 «크게» 나는
 * 자리는 창이 아니라 **직접 체이닝 뒤의 홉 검사**다 (Jcc 가 방금 쓴 플래그가 산 채로 넘어간다).
 * ★JRCXZ 는 rel8 — 건너뛰는 꼬리(ring 32 + 되돌림 3 + 플래그 병합 ≤ 25 + flush-8 32 + 에필로그 7
 *   ≈ 99 B)가 127 안이어야 한다.  `je_patch_fwd8` 이 넘치면 `overflow` 로 «본다» (조용히 감지
 *   않는다).
 * ★(집을 내린 wrap 몸 안에서 부르면 RCX 는 스크래치라 대피가 불필요하지만) 한 모양으로 둔다.
 * 돌려주는 것은 «CONT 로 뛰는 jrcxz 의 rel8 자리».  호출처가 DO_EXIT 몸(되돌림·병합·ring·
 * 에필로그)을 잇고 그 뒤에서 `je_patch_fwd8` 로 메운 다음 CONT 의 되돌림을 낸다. */
static inline UINT32 je_jrcxz_fwd(jit_emit_t *e)
{ je_u8(e, 0xE3); UINT32 site = e->len; je_u8(e, 0); return site; }
static inline void je_patch_fwd8(jit_emit_t *e, UINT32 site)
{
    if (site + 1u > e->len || site + 1u > e->cap) { e->overflow = 1; return; }
    UINT32 rel = e->len - (site + 1u);
    if (rel > 127u) { e->overflow = 1; return; }  /* rel8 밖 — 조용히 감지 않는다 */
    e->buf[site] = (UINT8)rel;
}
/* ── ★§mem-b — 플래그를 안 건드리는 BMI2 시프트·회전 (VEX 3 바이트 C4 형, 레지스터 ModRM).
 * `w` = 4(VEX.W0) · 8(VEX.W1).  map 2 = 0F38 · 3 = 0F3A,  pp 1 = 66 · 3 = F2.
 * ★BMI2 가 있는 호스트에서만 낸다 (`g_mem_b` — 기동 시 CPUID).  shlx/shrx 의 횟수는 32 비트형에서 5 비트, 64 비트형에서 6 비트로 접힌다. */
/* §win-a — BMI2 가 없는 호스트(A 판)의 코드를 내는 동안(`g_je_no_bmi2`) VEX 를 내면 표시한다 — 번역·A 스텁 굽기가 끝에서 보고
 *   strict 로 멈춘다.  이 호스트(BMI2 있음)에서 A 판을 강제해 시험해도 «A 경로에 섞인 BMI2» 가 #UD 대신 여기서 잡힌다. */
static UINT8 g_je_no_bmi2 __attribute__((unused));
static UINT8 g_je_bmi2_bad __attribute__((unused));
static inline void je_vex_rr(jit_emit_t *e, UINT8 w, UINT8 map, UINT8 pp, UINT8 vreg,
                             UINT8 op, UINT8 reg, UINT8 rm)
{
    if (g_je_no_bmi2) g_je_bmi2_bad = 1u;
    je_u8(e, 0xC4);
    je_u8(e, (UINT8)(((reg & 8u) ? 0u : 0x80u) | 0x40u /* ~X */ | ((rm & 8u) ? 0u : 0x20u) | map));
    je_u8(e, (UINT8)(((w == 8u) ? 0x80u : 0u) | (((~vreg) & 15u) << 3) | pp));
    je_u8(e, op);
    je_u8(e, (UINT8)(0xC0u | ((reg & 7u) << 3) | (rm & 7u)));
}
/* rorx dst, src, imm8 — VEX.LZ.F2.0F3A F0 /r ib (vvvv = 1111) */
static inline void je_rorx(jit_emit_t *e, UINT8 w, UINT8 dst, UINT8 src, UINT8 imm)
{ je_vex_rr(e, w, 3u, 3u, 0u, 0xF0u, dst, src); je_u8(e, imm); }
/* shlx dst, src, cnt — VEX.LZ.66.0F38 F7 /r (vvvv = cnt) */
static inline void je_shlx(jit_emit_t *e, UINT8 w, UINT8 dst, UINT8 src, UINT8 cnt)
{ je_vex_rr(e, w, 2u, 1u, cnt, 0xF7u, dst, src); }
/* shrx dst, src, cnt — VEX.LZ.F2.0F38 F7 /r (vvvv = cnt) */
static inline void je_shrx(jit_emit_t *e, UINT8 w, UINT8 dst, UINT8 src, UINT8 cnt)
{ je_vex_rr(e, w, 2u, 3u, cnt, 0xF7u, dst, src); }
/* lea dst(w), [base + index + disp] — w = 4(상위 0) · 8.  index 는 RSP 가 아니어야 한다. */
static inline void je_lea_bi(jit_emit_t *e, UINT8 w, UINT8 dst, UINT8 base, UINT8 index, int disp)
{ je_rex_x(e, w == 8u ? 8u : 4u, dst, index, base); je_u8(e, 0x8D); je_mem(e, dst, base, index, 0u, disp, 0); }
/* not hr (64 비트) — 플래그 불변 */
static inline void je_not64(jit_emit_t *e, UINT8 hr)
{ je_rex(e, 1, 0, hr); je_u8(e, 0xF7); je_modrm_ext(e, 2, hr); }
static inline UINT32 je_doorbell_ask_jrcxz(jit_emit_t *e, UINT64 a_bell)
{
    je_mov_rr_w(e, 4u, JR_RSI, JR_RCX);               /* mov esi, ecx  (집 대피)  */
    je_movabs(e, JR_RCX, a_bell);
    je_u8(e, 0x8B); je_u8(e, 0x09);                   /* mov ecx, [rcx]           */
    return je_jrcxz_fwd(e);                           /* jrcxz CONT               */
}
static inline void je_doorbell_jrcxz_restore(jit_emit_t *e)
{ je_mov_rr_w(e, 4u, JR_RCX, JR_RSI); }               /* mov ecx, esi             */
static inline void je_irq_window_ring(jit_emit_t *e, UINT64 a_jit_exit, UINT64 a_side_exit)
{
    UINT8 r = e->homes_live ? JR_RSI : JR_RAX;
    je_movabs(e, r, a_jit_exit);
    je_u8(e, 0xC7); je_u8(e, (UINT8)(0x00u | (r & 7u))); je_u32(e, 1);     /* mov dword [r], 1 */
    je_movabs(e, r, a_side_exit);
    je_u8(e, 0xC7); je_u8(e, (UINT8)(0x00u | (r & 7u))); je_u32(e, 1);     /* mov dword [r], 1 */
}
