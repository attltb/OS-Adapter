#ifndef GUEST_CPU_X86_JIT_INTERNAL_H
#define GUEST_CPU_X86_JIT_INTERNAL_H

/*
 * jit_internal.h — shared internals of the JIT CPU, across the
 * guest/cpu/x86/jit TUs.  NOT public API (that is jit_engine.h); this holds the
 * cross-file decode vocabulary and the handles those TUs reach across.
 */

#include <Zydis/Zydis.h>                 /* LOP_MAX = ZYDIS_MAX_OPERAND_COUNT_VISIBLE */
#include "guest/cpu/x86/jit/jit_engine.h"    /* jit_cpu_t; vcpu_t via vm.h */

/* ================================================================== */
/* CPU flag bits (RFLAGS) — shared by mmu / handlers / run / decode    */
/* ================================================================== */

#define RFLAGS_CF (1ULL << 0)
#define RFLAGS_PF (1ULL << 2)
#define RFLAGS_AF (1ULL << 4)
#define RFLAGS_ZF (1ULL << 6)
#define RFLAGS_SF (1ULL << 7)
#define RFLAGS_TF (1ULL << 8)
#define RFLAGS_IF (1ULL << 9)
#define RFLAGS_DF (1ULL << 10)
#define RFLAGS_OF (1ULL << 11)
#define RFLAGS_RF (1ULL << 16)   /* resume flag — cleared in a PUSHFD image */
#define RFLAGS_VM (1ULL << 17)   /* virtual-8086 mode (PE=1 but real-mode addr) */
#define RFLAGS_AC (1ULL << 18)   /* alignment check */
#define RFLAGS_VIF (1ULL << 19)  /* virtual interrupt flag (CR4.VME redirection) */
#define RFLAGS_VIP (1ULL << 20)  /* virtual interrupt pending */
#define RFLAGS_IOPL_MASK (3ULL << 12)  /* I/O privilege level field */

/* ================================================================== */
/* Decode vocabulary — shared by decode / handlers / jit / fpu         */
/* ================================================================== */

/* Lowered-operand kind / register class. */
enum { LOP_NONE = 0, LOP_REG, LOP_IMM, LOP_MEM, LOP_RAW, LOP_FARPTR, LOP_CREG, LOP_DREG };
enum { RK_NONE = 0, RK_GPR8L, RK_GPR8H, RK_GPR16, RK_GPR32, RK_SEG };

/* Visible-operand array size (Zydis orders visible operands first). */
#define LOP_MAX ZYDIS_MAX_OPERAND_COUNT_VISIBLE

/* ★디코더의 «자리 판정» — 종류·레지스터 계급·색인·폭뿐이고 EA 는 없다 (EA 는 `dmodrm_t`/`jea_t`). */
typedef struct { UINT8 kind, rk, slot, width; } iop_t;


/* ── ★★「베이스·인덱스 레지스터를 몇 바이트로 읽나」 — **주소 크기가 곧 그것**이다
 *
 * 16 비트 주소지정의 베이스·인덱스는 BX/BP/SI/DI (2 바이트), 32 비트는 E-레지스터
 * (4 바이트)이고, 둘이 섞이는 조합이 x86 에 없다.  ∴ `base_w`/`index_w` 는 «새
 * 정보» 가 아니라 `addr32` 의 다른 표현이다.
 *
 * ★그 사실이 여태 **두 자리에 다르게** 적혀 있었다:
 *     · 융합 디코더 — `bw = addr32 ? 4 : 2` (한 줄로 «세운다»)
 *     · Zydis 경로  — `ZydisRegisterGetClass(base) == GPR32 ? 4 : 2` (따로 «읽는다»)
 *   여기 한 벌을 세우고, 둘이 정말 같은 것을 말하는지는 `§jed-lopw` 가 매 번역마다
 *   센다 (출처가 둘이라 그 대조가 증거가 된다).
 * ★이것이 서는 이유는 «인수 풀» 이다 (1b-4): 그릇 `offset` 은 `a32` 를 싣고
 *   `base_w`/`index_w` 는 안 싣는다.  둘이 여기서 나온다면 안 실어도 된다. */
static inline UINT8 lop_addr_regw(UINT8 addr32) { return addr32 ? 4u : 2u; }

/* ★★「그 곱수가 표현 가능한가」 — **정책을 이름으로 세운다**.
 *   같은 변환에 정책이 둘이었다: 빠른 EA 머리는 예상 밖 값에 **거절**하고
 *   (`ea_shift_of` → 0xFF · `jit_emit_ea_offset_ref` → -1), `jit_emit_lea_ea` 는
 *   조용히 0 을 썼다.  표를 세 벌 두는 대신 «변환 한 벌 + 판정 한 벌» 로 가른다 —
 *   그러면 어느 쪽이 어떤 정책인지가 호출처에 **보인다**.
 * ★두 정책을 지금 합치지 «않는다»: LEA 쪽은 반환값이 없어 거절할 수 없고,
 *   합치려면 그 서명이 바뀐다.  오늘 두 디코더 모두 1·2·4·8 만 내므로 관측
 *   차이가 없고, 그 사실을 안 재고 합치는 것이 더 나쁘다. */
static inline int lop_scale_ok(UINT8 scale)
{
    return scale == 1u || scale == 2u || scale == 4u || scale == 8u;
}

/* ── EA 의 «필드 한 벌» — 선언된 그릇 `opnd<MEM,w>` 를 편 것 ──────────────────
 *   `seg`(1) + `offset`{base·index·shift·disp·a32}(8) + 축이 굽힌 접근 폭.
 *   디코더의 부산물(kind·rk·slot·imm)은 여기 없다.  `shift` 는 **미는 수**(로그)다. */
typedef struct {
    UINT8 base, base_w;      /* 0xFF = 없음 */
    UINT8 index, index_w;
    UINT8 shift;             /* 0..3 */
    UINT8 seg;               /* VM_SEG_* */
    UINT8 a32;
    UINT8 w;                 /* 접근 폭 — 자리 × 축의 상수 */
    /* ★★「값에 달린 주소」(`MEM<w>[seg : ea + v]`)의 **덧셈 레지스터** — 0 = 없음.
     *   §②③.  `v` 자체가 아니라 «어느 호스트 레지스터에 있나» 이고 그건 컴파일
     *   시점 상수다 (규약 `ARCHITECTURE.md` §4-a: `R8`–`R11`).
     * ★여기 사는 이유: `ea + v` 는 여전히 **오프셋**이라 그릇이 그것을 든다.
     *   세그먼트 번역은 이 뒤에 오고, 그래서 한계 검사가 «합» 을 본다. */
    UINT8 add;
    INT32 disp;
} jea_t;
/* ★★그릇은 «값» 으로 나른다 (2026-09-17, 사용자 결정 — memargs 슬롯 삭제).  느린 길의 C 는
 *   RSI 하나로 64 비트를 받아 여기서 편다.  블록에 표가 없으니 «블록이 찼다»(12 칸) 도 없다.
 *   배치: base 4(0xF = 없음) · index 4(같다) · shift 2 · seg 3 · a32 2 · add 4 · (5 빈) · w 8 · disp 32.
 *   base/index 는 게스트 슬롯 0..7 이라 4 비트에 든다.  w 는 x87 env/save 의 14·28·94·108 까지
 *   (FXSAVE 의 512 는 0) — 8 비트.  base_w/index_w 는 a32 에서 유도된다 (`lop_addr_regw` —
 *   JEA_A32_STACK(2) 도 4 로, 느린 길이 SS.D 로 다시 센다). */
static inline UINT64 jea_pack(const jea_t *j)
{
    return (UINT64)(j->base == 0xFFu ? 0xFu : (j->base & 0xFu))
         | ((UINT64)(j->index == 0xFFu ? 0xFu : (j->index & 0xFu)) << 4)
         | ((UINT64)(j->shift & 3u) << 8) | ((UINT64)(j->seg & 7u) << 10)
         | ((UINT64)(j->a32 & 3u) << 13) | ((UINT64)(j->add & 15u) << 15)
         | ((UINT64)j->w << 24) | ((UINT64)(UINT32)j->disp << 32);
}
static inline void jea_unpack(UINT64 p, jea_t *j)
{
    UINT8 b = (UINT8)(p & 0xFu), x = (UINT8)((p >> 4) & 0xFu);
    j->base  = (b == 0xFu) ? 0xFFu : b;   j->index = (x == 0xFu) ? 0xFFu : x;
    j->shift = (UINT8)((p >> 8) & 3u);    j->seg   = (UINT8)((p >> 10) & 7u);
    j->a32   = (UINT8)((p >> 13) & 3u);   j->add   = (UINT8)((p >> 15) & 15u);
    j->w     = (UINT8)(p >> 24);          j->disp  = (INT32)(UINT32)(p >> 32);
    j->base_w  = (j->base  != 0xFFu) ? lop_addr_regw(j->a32) : 0u;
    j->index_w = (j->index != 0xFFu) ? lop_addr_regw(j->a32) : 0u;
}
/* ★굽는 쪽이 부른다 — 편 것이 든 것과 다르면 (필드가 자리를 넘쳤다) 조용히 다른 접근이 된다.
 *   그래서 되풀어 대조하고 어긋나면 0 을 돌려 호출자가 죽인다 (§strict). */
static inline int jea_pack_ok(const jea_t *j, UINT64 *out)
{
    jea_t t; UINT64 p = jea_pack(j);
    jea_unpack(p, &t);
    if (t.base != j->base || t.index != j->index || t.shift != j->shift || t.seg != j->seg
        || t.a32 != j->a32 || t.w != j->w || t.add != j->add || t.disp != j->disp
        || (j->base  != 0xFFu && t.base_w  != j->base_w)
        || (j->index != 0xFFu && t.index_w != j->index_w)) return 0;
    *out = p; return 1;
}


/* ── `jea_t.w` 의 규약 — **접근 폭**이다 (2026-09-06, 사용자 결정) ──────────────
 *
 * 「접근 기구가 이 자리에서 **옮겨야 할 바이트 수**」이지 «피연산자 폭» 이 아니다:
 * 먼 포인터 m16:16 / m16:32 는 피연산자 폭 2·4 에 **접근 4·6** 이다 (오프셋 + 선택자를
 * «한 번에» 읽는다; 쪼개면 폴트가 두 번 나서 다른 기계다).  아래가 «아는 폭» 한 벌이다. */
static inline int lop_width_known(UINT8 w)
{ return w == 1u || w == 2u || w == 4u || w == 6u || w == 8u; }   /* ★8 — CMPXCHG8B m64 (R3 ⓚ) */

/* Per-instruction step result. */
typedef enum { STEP_OK, STEP_FALLBACK } step_res_t;   /* ★STEP_HALT 는 사라졌다 (③ 2026-09-17 — HLT 의 겹이 기다린다) */

/* A lowered, decoded instruction — the JIT's handler-CALL emit scratch and the
 * x87 / advance_rip handler argument.  Holds only the VISIBLE operands (lops). */
typedef struct dcache_ent {
    UINT8  mode;       /* bit0=is32 bit1=PE bit2=VM — decode depends on these */
    UINT16 mnemonic;   /* ZydisMnemonic */
    UINT8  ilen;       /* decoded instruction length (RIP advance) */
    UINT8  opw;        /* operand_width/8 (PUSH / near CALL/RET return-addr width) */
    UINT8  addr32;     /* address_width==32 (LOOP count-reg width) */
    UINT8  rep;        /* string REP class: 0=none 1=REP 2=REPE 3=REPNE */
    UINT8  branch_far; /* far CALL/RET/JMP — shape key + gap-log disambiguation */
} dcache_ent_t;

/* Backend-neutral decoded instruction: the decoder's output (jit/decode.c), holding
 * only the VISIBLE operands.  Consumed by the JIT translator's handler-CALL emit. */
typedef struct {
    UINT16 mnemonic;    /* ZydisMnemonic-compatible id                          */
    UINT8  ilen;        /* instruction length                                   */
    UINT8  opw;         /* operand_width / 8                                    */
    UINT8  addr32;      /* address_width == 32                                  */
    UINT8  rep;         /* 0=none 1=REP 2=REPE 3=REPNE                          */
    UINT8  mode;        /* dc_mode (bit0=is32 bit1=PE bit2=VM)                  */
    UINT8  opcount;     /* operand_count_visible                                */
    UINT8  branch_far;  /* far CALL/RET/JMP (meta.branch_type == FAR)           */
    UINT8  mpfx;        /* ★R3 ⓙ — SSE mandatory prefix 바이트 (0 · 0x66 · 0xF3 · 0xF2; F2/F3 가
                         *   66 을 이긴다 — 같은 니모닉이 MMX/XMM 으로 갈리는 자리: PADDB mm 대 PADDB xmm). */
    iop_t  op[LOP_MAX];
} idec_t;

/* ================================================================== */
/* MMU vocabulary — shared by mmu (jit/mmu.c) / handlers / run          */
/* ================================================================== */

/* PM segment-descriptor walk result.  PMSEG_FAULT: the walk hit a condition
 * that architecturally raises #GP/#NP(#SS) — vector + error code recorded in
 * g_pmflt_* for in-jit delivery via pm_deliver_fault.  PMSEG_FALLBACK: load
 * not modeled (paging miss on descriptor, gate/TSS transfer) → VM re-executes. */
typedef enum { PMSEG_OK, PMSEG_FALLBACK, PMSEG_FAULT } pmseg_res_t;

/* Data-access translation result (xlate_data): PG_OK (*phys valid), PG_FAULT
 * (#PF recorded in g_pgflt_*), PG_FALLBACK (spanning / PSE large / paging off —
 * caller keeps its existing xlate path). */
typedef enum { PG_OK, PG_FAULT, PG_FALLBACK } pg_res_t;

/* Software-TLB entry — caches linear-page → (frame, effective rw/us, the PTE/PDE
 * addresses for lazy accessed/dirty maintenance).  Invalidated ONLY on the
 * architectural flush events (burst boundary / CR3 / INVLPG), never on a PTE
 * memory write — that omission models a real CPU serving a stale cached
 * translation (see jit/mmu.c §TLB). */
typedef struct {
    UINT32 tag;        /* linear page (lin>>12); entry valid only if valid=1   */
    UINT32 frame;      /* 4KB-aligned physical frame base                       */
    UINT32 pte_a;      /* PTE physical address (0 for a 4MB page)               */
    UINT32 pde_a;      /* PDE physical address (for accessed-bit writeback)     */
    UINT8  valid;
    UINT8  rw;         /* effective writable (PDE.RW & PTE.RW)                   */
    UINT8  us;         /* effective user-accessible (PDE.US & PTE.US)           */
    UINT8  large;      /* 4MB PSE page (xlate_data still falls back on these)    */
    UINT8  accessed;   /* A already written back to PDE+PTE                      */
    UINT8  dirty;      /* D already written back to PTE                          */
    UINT8  fast;       /* §fast 비트: TLB_FAST_R 읽기 · TLB_FAST_W 쓰기 (소프트 EPT perm 을 비춘다) */
    UINT8 *hostpg;     /* guest_pages[frame>>12] when fast (NULL otherwise)      */
    /* ★§tlb-tags (2026-09-18, 레버 3) — «이 접근 부류에 허용되면 그 페이지 주소(lin & ~0xFFF), 아니면 절대 안
     *   맞는 값(TLB_TAG_NONE)».  valid·fast·accessed·dirty·us·rw·CR0.WP 가 전부 **값에 접혀** 있어 JIT 꼬리의
     *   게이트 여섯이 `cmp` 하나가 된다 (QEMU addr_read/addr_write).  꼬리는 «마지막 바이트의 페이지»(lin+w−1)
     *   로 비교하므로 페이지 걸침도 같은 비교에 접힌다.  ★파생값이다 — 정본은 위 필드들이고, 바뀌는 자리마다
     *   `tlb_tags_refresh` (채움 = `tlb_set_fast` 끝 · A/D 승격 · 죽이기). */
    UINT32 tag_rs, tag_ru;   /* 읽기: supervisor / user(CPL3) */
    UINT32 tag_ws, tag_wu;   /* 쓰기: supervisor / user */
    /* ★§proc (DESIGN-PROC §6) — 장치 프레임이면 그 MMIO 영역 포인터 (채움 `tlb_set_fast` 가 한 번 조회).
     *   hostpg 가 NULL 인 항목에서만 뜻이 있다.  느린 길 proc 이 `region_for` 없이 장치로 간다. */
    void  *region;
    /* ★§pte-watch (D) — 장치 항목의 «감시 세대».  채움이 PTE 가 사는 프레임을 쓰기 금지하고(`g_pte_framebits`,
     *   그 프레임의 쓰기는 전부 느린 길의 `dc_note_write` 를 지난다) 그때의 `g_pte_gen` 을 여기 둔다.  같으면 채운
     *   뒤로 PTE 프레임에 쓰기가 없었다 = 매 접근 PTE 되읽기(§AD-fresh)와 같은 답.  0 = 감시 불가(언제나 어긋남 — 일반 길).
     *   RAM 항목에선 뜻이 없다.  ★32 비트 — 랩은 `pte_gen_bump`(command.h)가 TLB 를 비워 끊는다. */
    union {
    struct {                /* ── 장치 항목 (hostpg == NULL) ── */
    UINT32 wgen;
    /* ★장치 프레임의 «내부 페이지 기준» = ((frame & A20) + 영역 delta) — 콜백의 내부 주소 = ipage + (lin & 0xFFF).  채움
     *   (`tlb_set_fast`)이 한 번 센다 (A20 이 바뀌면 TLB 가 통째로 비워진다 — a20.c).  RAM 항목에선 뜻이 없다. */
    UINT32 ipage;
    };
    };
} tlb_ent_t;
/* ★TLB_N 1024 → 4096 (2026-09-18, 사용자 관측: Win3.1 공명전에서 접근의 2.2 % 가 «직접 사상 충돌» 미스 — 비우기 0, 빈 항목 0).
 *   항목 64 B × 4096 = 256 KB (L2).  프레임 하나 비우기(`tlb_flush_gpa`)는 항목을 안 훑고 프레임 → 칸 역표(mmu.c)를 걷는다 ·
 *   범위 비우기는 4 B 짜리 그림자 배열 `g_tlb_frame[]`(16 KB)을 훑는다. */
#define TLB_N 4096u    /* direct-mapped, power of two */
#define TLB_ENT_SHIFT 6u
/* ★§tlb-hash — 칸 = 페이지 번호 + (페이지 번호 >> 8) 의 하위 12 비트.  `pg & (N−1)` 이면 4 GB 를 16 MB 마다 접어 같은 칸을 쓰는데,
 *   Win386 은 V86 쪽 낮은 페이지(0x000xx)와 VMM 페이지(0x800xx)를 번갈아 돌아 콜백마다 서로 밀어냈다 (드라이버 TLB 채우기의
 *   99.96 % 가 이 짝 — 2026-10-11 실측).  정렬된 16 MB 안에서는 여전히 충돌이 없다 (차 x 에 대해 x + (x >> 8) ≢ 0).
 *   ★덧셈인 이유: 낸 코드의 일부 자리는 호스트 플래그(= 게스트 플래그)를 못 건드린다 — `rorx`·`lea` 로 플래그 없이 센다.
 *   ★칸을 세는 자리는 전부 이 식이다: C(`TLB_IDX`) · 낸 코드(`je_tlb_slot*`) · 드라이버 · DSL(`memslow`·`flow`·`segload`). */
#define TLB_IDX(pg) ((((UINT32)(pg)) + ((UINT32)(pg) >> 8)) & (TLB_N - 1u))
#define TLB_TAG_NONE  1u   /* 홀수 — 페이지 주소와 절대 같지 않다 */
#define TLB_TAG_DEV   2u   /* §mmio-first — 장치 프레임의 태그 표식 (페이지 | 2).  NONE(1)과도 페이지 주소와도 안 같다 */
_Static_assert(sizeof(tlb_ent_t) == (1u << TLB_ENT_SHIFT), "tlb_ent_t 는 64 B 여야 한다 (꼬리 색인 shl)");
#define TLB_FAST_R 1u
#define TLB_FAST_W 2u

/* Packed register operand: the JIT bakes this as an immediate — exactly what
 * lreg_read_s/lreg_write_s need (rk/slot/width). */
#define LREG_PACK(L) ((UINT32)((L)->rk) | ((UINT32)((L)->slot) << 8) | ((UINT32)((L)->width) << 16))
#define LREG_RK(r)   ((UINT8)((r) & 0xFFu))
#define LREG_SLOT(r) ((UINT8)(((r) >> 8) & 0xFFu))
#define LREG_W(r)    ((UINT8)(((r) >> 16) & 0xFFu))

/* ================================================================== */
/* De-static'd cross-file handles                                      */
/* ================================================================== */

/* Defined in run/mmu (jit.c); consumed by jit/fpu.c. */
BOOLEAN xlate(const jit_cpu_t *c, UINT32 lin, UINT32 w, UINT32 *phys);   /* linear -> physical */
void    mmu_note_mode(const jit_cpu_t *c);   /* §pae-jit — CR0.PG ∧ CR4.PAE 표지 (mmu.c) */
void    str_touch_ad(jit_cpu_t *c, UINT32 lin, BOOLEAN is_write);
void    tlb_ad_probe(jit_cpu_t *c, UINT32 lin, BOOLEAN is_write);   /* §AD-fresh pre-check */  /* string-op PTE A/D maintenance */
void    advance_rip(jit_cpu_t *c, const dcache_ent_t *e);          /* RIP += ilen */
BOOLEAN seg_is_realmode_style(const jit_cpu_t *c);                 /* real/V86 segmentation? */
void    fetch15(vcpu_t *v, const jit_cpu_t *c, UINT8 ib[15]);      /* fetch <=15 insn bytes at CS:rip */
void    fetch15_at(vcpu_t *v, const jit_cpu_t *c, UINT64 off, UINT8 ib[15]);   /* … at CS:off */
/* 번역 한 블록의 인출 페이지 — 블록의 명령은 한 선형 페이지 안이라 변환은 처음 한 번이면 된다 (번역 중엔 게스트가 안 돈다). */
typedef struct { UINT32 lpg; const UINT8 *host; } fetch_pgc_t;
const UINT8 *fetch15_blk(vcpu_t *v, const jit_cpu_t *c, UINT64 off, UINT8 bounce[15], fetch_pgc_t *pc);
/* §fetch-pf — 명령 페치가 못 읽은 선형 주소에서 CPU 가 내는 #PF (mmu.c).  NONE = 그 주소는 폴트가 아니다. */
typedef enum { FETCH_PF_NONE, FETCH_PF_DELIVERED, FETCH_PF_UNDELIVERED } fetch_pf_t;
fetch_pf_t jit_fetch_pf(vcpu_t *v, jit_cpu_t *c, UINT32 bad_lin);
int     seg_index_from_zydis(ZydisRegister r);                       /* Zydis seg reg -> VM_SEG_* */
extern ZydisDecoder g_dec16, g_dec32;                                /* shared Zydis decoders (init in jit.c) */

/* Defined in jit/fpu.c; consumed by the JIT translator (jit_scalar_entry). */

/* Block-level FPU bracket for native-x87 JIT (DESIGN-JIT-X87 M1).  Defined in
 * jit/fpu.c; the emitter CALLs these at a native FP-run block's entry/exit with
 * v = g_jit_vcpu baked into RDI (handler-CALL ABI). */
void jit_x87_import(vcpu_t *v);   /* §x87-always — 이미지 → 실리콘 (fpu.c) */
void jit_x87_export(vcpu_t *v);   /* §x87-always — 실리콘 → 이미지 (실리콘은 그대로) */

/* ★§x87-mf-arm / §x87-unmasked-arm — 언마스크 게이트가
 * 사라진 자리를 메우는 둘.  `jit_fpu_block_mf` 는 FP 블록 진입에서 「SW.ES 보류 →
 * #MF」를 **예약**한다 (배달은 디스패처; 거기서만 rip 이 폴트한 명령이다).
 * `g_x87_blk_unm` 은 이 블록을 도는 동안 게스트가 언마스크한 예외 비트로, op 마다
 * JIT 이 낸 `fnstsw ax` + `test` 가 읽는다. */
BOOLEAN jit_fpu_block_mf(jit_cpu_t *c);
extern volatile UINT16 g_x87_cw_patch; extern volatile UINT8 g_x87_cw_patched;   /* §x87-silicon-trap ③ */
JIT_ABI void    jit_fpu_block_nm(jit_cpu_t *c);   /* §x87-nm-arm — CR0.EM|TS → #NM 예약 */
JIT_ABI void    jit_fpu_block_mmx(jit_cpu_t *c);  /* §c1-simd-guard — MMX: CR0.EM → #UD · TS → #NM 예약 */
extern UINT64 g_x87_suppressed;

/* ── ★★§x87-ptr — 「마지막 FP 명령」의 포인터 그림자 ──────────────────────────
 *
 * x87 은 FIP/FCS/FOP(+ 메모리 폼이면 FDP/FDS)를 «마지막 비-제어 FP 명령» 의 것으로
 * 들고 있고, env 저장 명령(FNSAVE/FNSTENV)이 그것을 게스트에게 준다.  64비트 호스트
 * 실리콘은 그 내부 레지스터를 **기록도 round-trip 도 안 한다**(fpu.c 머리말 실측)
 * 이므로 그림자를 우리가 든다.
 *
 * ★**칸을 구조체 하나로 모은 이유**: 이제 쓰는 쪽이 둘이다 — C(`ih_x87` 위임)와
 *   **JIT 이 낸 코드**(네이티브 FP op 자리).  뒤엣것은 절대 주소를 즉치로 굽는데,
 *   칸이 다섯 개 전역이면 `movabs` 가 다섯 번 난다.  한 벌로 모으면 베이스 하나에
 *   변위로 닿는다.
 * ★칸 순서는 **FNSAVE/FXSAVE 가 읽는 순서가 아니다** — 정렬만 본다 (포장 구멍 0).
 *   이미지로의 변환은 `fpu.c` 가 한다. */
typedef struct {
    UINT32 fip;      /* +0  — 명령 자신의 오프셋 (모드 폭으로 마스크된 값) */
    UINT16 fcs;      /* +4  — 그때의 CS 셀렉터 */
    UINT16 fop_raw;  /* +6  — 게스트의 «원래» 두 바이트 `opcode | ModRM << 8` (명령 자리에서 즉치 한 번에 적는다).
                      *   FOP(`(opcode & 7) << 8 | ModRM`)는 읽는 쪽(env 저장·FXSAVE 이미지)이 `x87_fop_of_raw` 로 푼다 —
                      *   JIT 자리가 매 명령 바이트를 쪼개지 않게 (§x87-fop-raw, 2026-09-27). */
    UINT32 fdp;      /* +8  — 메모리 피연산자의 오프셋 (reg-form 은 안 건드린다) */
    UINT16 fds;      /* +12 — 그 세그먼트의 셀렉터 */
    UINT16 _pad;
} x87_ptrs_t;
extern x87_ptrs_t g_x87_ptrs;
static inline UINT16 x87_fop_of_raw(UINT16 raw) { return (UINT16)(((raw & 7u) << 8) | (raw >> 8)); }
static inline UINT16 x87_raw_of_fop(UINT16 fop) { return (UINT16)((0xD8u | ((fop >> 8) & 7u)) | ((fop & 0xFFu) << 8)); }
extern UINT32     g_x87_wb_len;   /* §x87-stage-wb — 걸친 저장 예약 (0 = 없음) */

/* ★§x87-deferred-flush — 브래킷 자신이 드는 «지금 얹혀 있다» 한 비트.
 * JIT 을 나가는 C 자리가 이것을 보고, 상주 구간 «안» 에서 bail 한 블록의 못 내려온
 * 상주를 내린다 (바일마다 flush 를 굽지 않는 이유는 fpu.c 의 주석). */


/* 네이티브 mem-form x87.  정의는 `jit/fpu.c`.  접근은 «복사» 가 아니라
 * «호스트 주소» 이고(아래 `jit_x87_ptr`), `jit_x87_mem_form` 이 어떤 폼을 네이티브로
 * 내는지 분류한다 (그 표가 길이·방향의 정본이다). */
/* ★★mem-form 의 «호스트 주소».  빠른 게이트가 떨어졌을 때만 불린다: TLB 를
 * 채우고 검사한 뒤 **게스트 피연산자의 호스트 포인터**를 돌려준다.  0 = 못 준다
 * (페이지 걸침·MMIO·레거시 창·코드 라인·워치포인트 무장) → 블록이 바일하고 그
 * 명령은 `ih_x87` 위임이 받는다.  ∴ staging 버퍼도 write-back 계약도 안 산다. */
/* §store-native 의 게이트 워드 — 0 이 아니면 「게스트 쓰기는 옛 깔때기로」다
 * (워치포인트·VGA 기록기·소프트 브레이크포인트가 무장하면 선다).  발행된 코드가
 * 매번 읽고, x87 의 느린 팔도 같은 워드를 본다 (정의는 `jit.c`). */
extern UINT32 g_jit_store_native_off;
/* §load-native — ≠0 = 네이티브 읽기 금지(읽기 워치포인트 무장) → 읽기가 정본 깔때기
 * (lmem_get_core, wwatch_load)로.  store 대칭.  발행 코드·DSL proc(load_native_off)이 읽는다. */
extern UINT32 g_load_native_off;
UINT8  *jit_x87_ptr(jit_cpu_t *c, const jea_t *J, UINT32 len, UINT32 is_write);
JIT_ABI UINT8  *jit_x87_ptr_p(jit_cpu_t *c, UINT64 pj, UINT32 len, UINT32 is_write);   /* JIT 입구 — 편 그릇 */
/* ★env 폼(FNSTENV/FLDENV/FNSAVE/FRSTOR)의 길이(접두사 의존)를 세째 바이트로 답한다; 겹은 호스트 주소를 받는다. */
BOOLEAN jit_x87_env_form(UINT8 op, UINT8 modrm, UINT8 opsz, UINT32 *len, BOOLEAN *store);
JIT_ABI UINT32  jit_helper_x87_env(jit_cpu_t *c, UINT64 insn, UINT64 ptr);
extern UINT64 g_x87_ptr_slow, g_x87_ptr_fail;   /* 겹이 불린 / 못 준 횟수 */
/* ★§x87-ptr-why — 거절의 «이유».  갭 로거가 `[jit-gap]` 줄에 붙인다 (계약은
 * `fpu.c` 의 같은 태그: 겹이 부를 때마다 비우고, 로거가 읽고 다시 비운다). */
enum { X87WHY_NONE = 0, X87WHY_SPAN, X87WHY_STORENAT, X87WHY_PGFLT,
       X87WHY_XLATE, X87WHY_CODELINE, X87WHY_HOSTPTR, X87WHY_SELFMOD, X87WHY_SEG, X87WHY_N };
/* §seg-gate 의 정본 (handlers.c) — 세그먼트 «usable·권한·한계(expand-down 포함)» 검사.  0 = 허용, 아니면 벡터(13/12).
 *   ★x87/SIMD mem 폼도 이것을 지난다 (2026-09-18 감사: 그 경로엔 페이징 검사만 있었다). */
UINT8 seg_access_vec(jit_cpu_t *c, UINT8 seg_idx, UINT32 off, UINT32 width, BOOLEAN is_write);
extern UINT8  g_x87_ptr_why;
extern UINT32 g_x87_ptr_why_lin;
extern UINT8  g_x87_ptr_why_w;
extern UINT32 g_x87_ptr_why_gpa;      /* 판정이 실제로 쓴 주소 */
extern UINT8  g_x87_ptr_why_gpa_ok;   /* 0 = 그 갈래엔 gpa 가 없다 (0 은 멀쩡한 값이다) */
extern const char *const g_x87_why_name[X87WHY_N];
UINT8  *mem_fast_hostptr(UINT32 gpa, BOOLEAN is_write);   /* §fast 자격 = 소프트 EPT (R/W) — 정의는 `mmu.c` */
void    tlb_dev_rewatch(tlb_ent_t *t);   /* §pte-watch — 일반 길이 장치 항목을 검증한 뒤 감시 세대를 다시 건다 */
extern void  *g_sg_region;     /* §smc-guard 3b — 강제 모드의 코드 페이지 영역 (NULL = 없음) */
extern UINT8 *g_sg_protbits;   /* §smc-guard 2 단계 — 블록이 있는 페이지 (jit_smcguard.inc) · mmu.c `tlb_set_fast` 가 W 를 안 준다 */
BOOLEAN tlb_ad_fresh_pub(tlb_ent_t *t, BOOLEAN is_write);  /* §proc 잎 — `tlb_ad_fresh` 그대로 (장치 프레임의 PTE 되읽기) */
BOOLEAN jit_x87_mem_form(UINT8 op, UINT8 modrm, UINT32 *len, BOOLEAN *store);
/* ★R3 `simd` — MMX/SSE mem-form 표 · 즉치 첫 바이트의 접두사 · 게이트 겹 (fpu.c) */
BOOLEAN jit_simd_mem_form(UINT8 pfx, UINT8 op2, UINT8 modrm, UINT32 *len, BOOLEAN *store, BOOLEAN *align);
/* §clflush — CLFLUSH 의 피연산자 «길이» 표지.  x87·SIMD 메모리 폼에 1 B 짜리는 없다 (가장 작은 것 = m16) — 포인터 해결자가
 *   이 길이를 «검사만 · 데이터 안 옮김» 으로 읽는다. */
#define X87_LEN_CLFLUSH 1u
BOOLEAN jit_simd_op_form(UINT8 pfx, UINT8 op2, UINT8 modrm, BOOLEAN *xmm, BOOLEAN *imm8);
JIT_ABI UINT32  jit_helper_simd_gate(jit_cpu_t *c, UINT32 xmm);
/* ★§xmm-res (fpu.c) — 게스트 XMM 상주.  가드 = C 로 들어가는 자리마다 «상주면 내린다». */
extern volatile UINT32 g_simd_mtr_on;
void jit_simd_init(void);   /* §xmm-r0 — 호스트 MXCSR 잡기 · SIMD_METER · XMM_CHECK */
JIT_ABI void jit_xmm_spill_c(jit_cpu_t *c, UINT64 site);
void jit_strict_die_ext(const char *what, const char *detail);
JIT_ABI void jit_xmm_guard_active(UINT64 site);
const char *jit_xmm_site_name(UINT64 site, char *buf, UINT32 cap);   /* jit.c — 내린 자리 이름 (계측) */
/* C 입구 가드 — 함수의 «첫 문장».  ★앞의 asm 이 XMM 을 다 깬다고 알려 gcc 가 가드 앞에서 XMM 을 쓴 값을 뒤로 들고 가지 못하게 한다
 *   (가드 앞에서 XMM 을 쓰면 상주한 게스트 값이 깨진다). */
#define JIT_XMM_CLOB_ "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"
#define JIT_XMM_GUARD_C(cc) do { __asm__ volatile("" ::: "memory", JIT_XMM_CLOB_); \
        if (__builtin_expect((cc) != 0 && (cc)->xmm_res, 0)) jit_xmm_spill_c((cc), (UINT64)(UINTN)__builtin_return_address(0)); } while (0)
/* ★§guard-cheap — 함수 호출이 아니라 인라인 비교 (`jit_xmm_guard_active` 는 general-regs-only 라 gcc 가 인라인하지 않는다 — 매번 call).
 *   `g_jit_active_c` 는 아래 (선언 순서) — 매크로라 쓰는 자리에서 풀린다. */
#define JIT_XMM_GUARD() do { __asm__ volatile("" ::: "memory", JIT_XMM_CLOB_); \
        jit_cpu_t *gc_ = g_jit_active_c; \
        if (__builtin_expect(gc_ != 0 && gc_->xmm_res, 0)) jit_xmm_spill_c(gc_, (UINT64)(UINTN)__builtin_return_address(0)); } while (0)
extern BOOLEAN  g_xmm_guard_on;   /* §guard-sse — asm 가드를 구웠나 (부품에 SSE) */
JIT_ABI UINT32  jit_helper_sse_gate_load(jit_cpu_t *c);   /* §sse-fast — 게이트 (xmm=1) + 싣기 (빠른 SSE 꼴의 느린 팔) */
extern UINT8   g_xmm_check, g_xmm_nores;               /* §xmm-res 진단 노브 — 켜면 SSE 는 옛 꼴 (번역 시점) */
JIT_ABI void    jit_simd_xmm_enter(jit_cpu_t *c);   /* XMM/MXCSR 게스트 → 호스트 (번역 코드가 스스로 든다) */
JIT_ABI void    jit_simd_xmm_leave(jit_cpu_t *c);
JIT_ABI UINT32  jit_helper_x87_fxsr(jit_cpu_t *c, UINT64 insn, UINT64 ptr);   /* FXSAVE/FXRSTOR m512 */
JIT_ABI BOOLEAN jit_x87_stage_commit(jit_cpu_t *c);   /* §x87-stage-wb — 걸친 저장의 되쓰기 (명령 꼬리) */

/* Defined in jit/decode.c; consumed by the JIT translator/emit (jit.c). */
BOOLEAN mn_is_x87(UINT16 mn);
BOOLEAN mn_is_mmx(UINT16 mn);
BOOLEAN mn_is_sse(UINT16 mn);
void    zydis_to_idec(const ZydisDecodedInstruction *insn,
                      const ZydisDecodedOperand *ops, UINT8 mode, idec_t *d);
BOOLEAN read_imm(const UINT8 *ib, UINT32 *pp, UINT8 n, UINT64 *out);
BOOLEAN read_imm_zx(const UINT8 *ib, UINT32 *pp, UINT8 n, UINT64 *out);
/* ── ★§imm-patch — 이 명령의 «상수 필드» (디코더의 사실) ─────────────────────────
 *
 * x86 명령 안에서 imm·disp 가 «어느 바이트» 에 있나는 디코더가 읽는 순간에만 안다
 * (prefix→opcode→modrm→sib→disp→imm 의 위치는 정의상 유일하다).  `read_imm*` 와
 * `decode_modrm_raw` 가 읽으면서 여기 적고, 번역 루프가 명령마다 비운다 (`g_jcf_n = 0`).
 * 소비자는 놓기(`jimp_note_hole`, jit_immpatch.inc): 「IMM 값 구멍이 이 필드를
 * **그대로** 담았나」를 판정해 블록의 즉치 자리표를 만든다.  그 표가 있으면 게스트가
 * 즉치만 고쳤을 때(Doom 의 자기수정 렌더러) 재번역 대신 호스트 즉치를 갱신한다.
 * ★`off` 는 명령 시작 기준 · `raw` 는 바이트를 그대로 LE 로 편 값(부호확장 없음). */
enum { JCF_IMM = 1u, JCF_DISP = 2u };
#define JCF_MAX 8u
typedef struct { UINT8 off, width, kind; UINT32 raw; } jcf_t;
extern jcf_t g_jcf[JCF_MAX];
extern UINT8 g_jcf_n;
void    jcf_note(UINT8 off, UINT8 width, UINT8 kind, UINT32 raw);
/* 디코드의 «판단» 한 벌 (G2) — 렌더링이 아니다.  ★`shift` 는 로그다 (그릇 `shift_amt`). */
typedef struct {
    UINT8 is_reg;      /* mod == 3 — 그러면 아래 EA 칸은 뜻이 없다 */
    UINT8 rm_slot;     /* is_reg 일 때의 레지스터 자리 */
    UINT8 base, index; /* 0xFF = 없음 */
    UINT8 shift;       /* 0..3 — «얼마나» 미는가 */
    UINT8 seg;         /* VM_SEG_* (접두사가 이미 반영된 값) */
    UINT8 a32;
    INT32 disp;
} dmodrm_t;

/* ★§modrm-table — ModRM 은 표를 짚는다 (decode.c 가 기동 때 한 번 채운다 — 규칙은 거기 한 벌).  번역 핫패스에서 펼쳐진다.
 *   칸은 mod · rm 다섯 비트로만 정해진다 (reg 세 비트는 칸을 안 가른다) — [addr32][mod << 3 | rm] 64 칸 × 2 B = 128 B (캐시 줄 둘 ·
 *   DESIGN-JIT-EMIT-C §9).  칸 비트: 0-3 base (15 = 없음) · 4-7 index (15 = 없음) · 8 SS 기본 · 9-10 disp 폭 (0 · 1 · 2 · 4) ·
 *   11 SIB 가 뒤따른다 · 12 레지스터.  SIB 는 표 없이 비트로: shift = sb >> 6 · index = (sb >> 3) & 7 (4 = 없음) · base = sb & 7 ·
 *   기본 세그먼트 = base 4 · 5 면 SS (base 5 의 mod 0 — disp32 · DS — 는 아래가 가른다). */
#define DMRM_SS   0x100u
#define DMRM_SIB  0x800u
#define DMRM_REG  0x1000u
extern UINT16 g_dmrm[2][32];   /* [addr32][mod << 3 | rm] */
static inline BOOLEAN decode_modrm_raw(const UINT8 *ib, UINT32 *pp, BOOLEAN addr32,
                                       int seg_ovr, dmodrm_t *o, UINT8 *regf)
{
    if (*pp >= 15) return FALSE;
    const UINT8 m = ib[(*pp)++];
    const UINT32 t = g_dmrm[addr32 ? 1 : 0][((m >> 3) & 0x18u) | (m & 7u)];
    *regf = (m >> 3) & 7u;
    if (t & DMRM_REG) {
        o->is_reg = 1u; o->rm_slot = m & 7u; o->base = o->index = 0xFFu; o->shift = 0; o->seg = 0; o->a32 = 0; o->disp = 0;
        return TRUE;
    }
    static const UINT8 dsz[4] = { 0u, 1u, 2u, 4u };
    UINT8 base = (UINT8)(t & 15u), index = (UINT8)((t >> 4) & 15u), shift = 0;
    UINT8 seg = (t & DMRM_SS) ? VM_SEG_SS : VM_SEG_DS, dispsz = dsz[(t >> 9) & 3u];
    if (base == 15u) base = 0xFFu;
    if (index == 15u) index = 0xFFu;
    if (t & DMRM_SIB) {
        if (*pp >= 15) return FALSE;
        const UINT8 sb = ib[(*pp)++], sbase = (UINT8)(sb & 7u), sidx = (UINT8)((sb >> 3) & 7u);
        index = (sidx != 4u) ? sidx : 0xFFu; shift = (UINT8)(sb >> 6);
        if (sbase == 5u && (m >> 6) == 0u) { base = 0xFFu; dispsz = 4u; seg = VM_SEG_DS; }
        else                               { base = sbase; seg = (sbase == 4u || sbase == 5u) ? VM_SEG_SS : VM_SEG_DS; }
    }
    INT32 disp = 0;
    if (dispsz) {
        if (*pp + (UINT32)dispsz > 15) return FALSE;
        UINT32 raw = 0;
        for (UINT32 i = 0; i < dispsz; i++) raw |= (UINT32)ib[*pp + i] << (8u * i);
        if (g_jcf_n != 0xFF) jcf_note((UINT8)*pp, dispsz, JCF_DISP, raw);   /* §imm-patch */
        disp = (dispsz == 1u) ? (INT32)(INT8)raw : (dispsz == 2u) ? (INT32)(INT16)raw : (INT32)raw;
        *pp += dispsz;
    }
    o->is_reg = 0; o->rm_slot = 0; o->base = base; o->index = index; o->shift = shift;
    o->seg = (UINT8)((seg_ovr >= 0) ? seg_ovr : seg); o->a32 = addr32 ? 1u : 0u; o->disp = disp;
    return TRUE;
}
/* `o` 는 «판단» 을 그대로 돌려받는 자리다. */
static inline BOOLEAN decode_modrm(const UINT8 *ib, UINT32 *pp, BOOLEAN addr32,
                                   int seg_ovr, UINT8 width, dmodrm_t *o, UINT8 *regf)
{
    (void)width;                        /* 폭은 자리의 축이다 — 방출기가 든다 */
    return decode_modrm_raw(ib, pp, addr32, seg_ovr, o, regf);
}

BOOLEAN jit_decode(const UINT8 *ib, UINT8 mode, idec_t *dec);

/* ---- jit/mmu.c — the MMU base layer (split #3) ----------------------------- */

/* State: defined in jit/mmu.c; the pending-fault flags + the soft TLB are read
 * across the boundary (run loop per-step clear; handler walk sets g_pmflt). */
/* ★§dview — 한 명령 안의 시스템 표 페이지 창 (mmu.c): 범위를 연 동안 `read_desc8` · `sys_rd` 가 «처음» 짚은 페이지를 적어 두고, 같은
 *   페이지를 다시 읽으면 변환 없이 호스트로 읽는다.  여는 쪽이 언제나 닫는다 — 변환이 바뀌는 사건(CR3)을 넘기지 않는다.
 *   ★태스크 전환의 커밋 뒤(서술자 최대 일곱이 GDT 한 페이지)에만 연다: 같은 바이너리 대조로 전환 1 730 → 1 550 tsc.  인터럽트
 *   전달은 페이지마다 한 번씩만 읽어 재사용이 없다 — 켜면 V86 전달이 ~50 tsc 느려졌다 (2026-10-21). */
typedef struct { UINT32 on, n, lpg[6]; const UINT8 *h[6]; } dview_t;
extern dview_t g_dview;
static inline void dview_begin(void) { g_dview.on = 1u; g_dview.n = 0; }
static inline void dview_close(void) { g_dview.on = 0u; g_dview.n = 0; }
void dview_note_(UINT32 lin, UINT32 phys);
static inline void dview_note(UINT32 lin, UINT32 phys) { if (g_dview.on) dview_note_(lin, phys); }   /* 짚은 결과를 적는다 (범위 안 · RAM 페이지만) */
static inline const UINT8 *dview_find(UINT32 lin, UINT32 len)
{
    if ((lin & 0xFFFu) + len > 0x1000u) return (const UINT8 *)0;
    for (UINT32 i = 0; i < g_dview.n; i++) if (g_dview.lpg[i] == (lin >> 12)) return g_dview.h[i] + (lin & 0xFFFu);
    return (const UINT8 *)0;
}
extern tlb_ent_t *g_tlb_base;   /* §tlb-ctx — 지금 맥락의 소프트 TLB (TLB_N 칸).  번역 코드는 이 칸을 abs32 로 읽는다 (주소를 굽지 않는다) */
#define g_tlb g_tlb_base
/* §win0 — 게스트 선형 창 (DESIGN-JIT-RING0 §4 단계 0 · 링 0 VM 이 서면 켠다).  정의·수명은 mmu.c. */
extern UINT8  g_win_on;
extern UINT64 g_win_base;
extern UINT8  g_win_pg_on;      /* §win-pg — PG=1 창 두 벌 (0 감독자 · 1 사용자) */
extern UINT8  g_win_vm;         /* §ring0 B2 — 창이 링 0 VM 안: 꼬리 = gs 접두 · 폴트 = VM 안 #PF */
#define WIN_VM_TAIL 9u           /* VM 꼬리: 자리 nop8 (`0F 1F 84 [wfl] [wfa] [착지 rel24]`) · pop rcx 1 — 그 뒤 창 판 본문 (§win-frag) */
/* §win-land — 착지 주소는 자리 nop8 의 마지막 3 바이트 (nop8 끝 기준 부호 있는 24 비트) — 처리기가 폴트 RIP 앞의 꼬리에서 읽는다
 *   (빠른 길은 착지를 레지스터에 안 싣는다).  자리 고침이 nop8 머리 5 바이트를 `jmp`/`call rel32` 로 덮어도 이 3 바이트는 남는다. */
static inline UINT8 *jit_win_land(UINT8 *t) { INT32 d = (INT32)((UINT32)t[5] | ((UINT32)t[6] << 8) | ((UINT32)t[7] << 16)); d = (d << 8) >> 8; return t + 8 + d; }
extern UINT64 g_pgw_base[2];
void win_init(void);
void win_report(void);
void win_stats_delta(void);   /* JIT_STATS=link — 창 계수의 창 델타 */
extern BOOLEAN   g_pmflt_set;   /* PM walk-classified fault pending? */
extern BOOLEAN   g_pgflt_set;   /* #PF (xlate_data) pending? */

/* §straddle — how far the LAST fetch15 got.  <15 means the tail is zero-fill, not
 * code: any decode whose ilen reaches past g_fetch_valid is a fiction and must
 * become the #PF the CPU raises at g_fetch_badlin instead of being executed. */
extern UINT8     g_fetch_valid;
extern UINT32    g_fetch_badlin;

/* Defined in jit/mmu.c; consumed by jit.c (handlers / run) and jit/fpu.c.
 * (xlate / lmem_off / fetch15 / seg_is_realmode_style already declared above.) */
void        load_seg_realmode(jit_cpu_t *c, int seg_idx, UINT16 sel);


BOOLEAN     pushf_interpretable(const jit_cpu_t *c);
BOOLEAN     if_writable(const jit_cpu_t *c);
pmseg_res_t pm_fault(UINT8 vec, UINT16 err);
step_res_t  pm_deliver_fault(vcpu_t *v, jit_cpu_t *c);
/* ★폴트-클래스 전달 한 벌 (RF 를 밀린 이미지에 세운다) — PM/V86.  `pm_deliver_fault`
 * 와 JIT 의 `jit_deliver_fault` 가 같은 것을 부른다 (mmu.c 의 머리말). */
BOOLEAN     fault_deliver_rf(vcpu_t *v, jit_cpu_t *c, UINT8 vec, INT32 err);
step_res_t  pg_deliver_fault(vcpu_t *v, jit_cpu_t *c);
BOOLEAN     v86_iopl_gp(const jit_cpu_t *c);
void        tlb_flush_all(void);
void        tlb_cr3_reload(void);       /* §ptw — MOV CR3 같은 값 (mmu.c) */
void        tlb_cr3_switch(UINT32 oldv, UINT32 newv);   /* §win-ctx — MOV CR3 값이 바뀜 (mmu.c) */
void        ptw_untrust_vm(void);       /* §ptw — VM 왕복 뒤 (run.c) */
void        tlb_invlpg_page(UINT32 lin, BOOLEAN pse);   /* §invlpg-lin — INVLPG: 그 페이지만 (mmu.c) */
void        tlb_set_wp(BOOLEAN wp);   /* §tlb-tags — CR0.WP 의 채움 시점 값 */
tlb_ent_t  *tlb_lookup(UINT32 lin);
BOOLEAN     read_desc8(jit_cpu_t *c, UINT32 lin, UINT8 d[8]);
/* 시스템 접근 (handlers.c) — 선형 주소, U/S 무시, 4 KB 페이지 걸침 허용 (IDT·TSS·링 전환 프레임은 정렬이
 * 보장되지 않는다).  FALSE = 페이지 없음.  쓰기 전에는 sys_probe 로 전부 짚는다. */
BOOLEAN     sys_rd(jit_cpu_t *c, UINT32 lin, UINT32 w, UINT32 *out);
BOOLEAN     sys_wr(jit_cpu_t *c, UINT32 lin, UINT32 w, UINT32 val);
BOOLEAN     sys_probe(jit_cpu_t *c, UINT32 lin, UINT32 len);
/* §frame-once — 선형 [lin, lin+len) 이 한 페이지 안이고 present 면 물리 주소 하나 (FALSE = 걸침·없음 → 슬롯 길). */
static inline BOOLEAN sys_span_phys(jit_cpu_t *c, UINT32 lin, UINT32 len, UINT32 *phys)
{ return ((lin & 0xFFFu) + len) <= 0x1000u && xlate(c, lin, len, phys); }
void        write_desc_byte(jit_cpu_t *c, UINT32 lin, UINT32 idx, UINT8 val);
pg_res_t    xlate_data(jit_cpu_t *c, UINT32 lin, UINT32 w, BOOLEAN is_write, UINT32 *phys);
void        pg_fault_sys_read(jit_cpu_t *c, UINT32 lin);   /* 서술자 읽기의 페이지 없음 → #PF 대기 (오류 코드 0) */
BOOLEAN     lin_read_split(jit_cpu_t *c, UINT32 lin, UINT32 w, UINT64 *out, BOOLEAN wr);   /* wr = RMW 의 읽기 (쓰기 의도로 폴트) */
BOOLEAN     lin_write_split(jit_cpu_t *c, UINT32 lin, UINT32 w, UINT64 val);
BOOLEAN     lreg_read_s(jit_cpu_t *c, UINT32 rid, UINT64 *out);
BOOLEAN     lreg_write_s(jit_cpu_t *c, UINT32 rid, UINT64 val);

/* 장치 접근 괄호 (§2.8 모델 B) — 지금은 할 일이 없어 빈 인라인이다 (호출 비용 0).  자리는 남긴다: 장치
 * 접근을 계량하거나 가를 일이 생기면 여기 몸을 채운다 (정책 설명은 run.c 의 같은 이름 절). */
static inline void jit_dev_enter(void) { }
static inline void jit_dev_leave(void) { }

/* Defined in jit.c (run/handlers — moves in split #4); called by jit/mmu.c's
 * fault-delivery wrappers (pm_deliver_fault / pg_deliver_fault). */
BOOLEAN jit_deliver_intr_pm (vcpu_t *v, jit_cpu_t *c, UINT8 vec, BOOLEAN is_software, INT32 errcode);
BOOLEAN jit_deliver_intr_v86(vcpu_t *v, jit_cpu_t *c, UINT8 vec, BOOLEAN is_software, INT32 errcode);

/* Bochs protected_mode_int gate pre-check outcome, recorded by jit_deliver_intr_v86
 * when a V86 INT n hits a gate that architecturally FAULTS (vs an unmodeled edge that
 * bails to the VM): the vector (13=#GP / 11=#NP, 0=none) + error code (vec*8+2).  Lets
 * ih_int_vec deliver the fault in-jit (EMM386 #GP-reflection of INT n through its
 * empty IVT-shadow gates — the DOS-idle INT 16h/1Ch/28h flood). */
extern UINT8  g_v86_gate_fault_vec;
extern UINT16 g_v86_gate_fault_err;

/* PM twin: jit_deliver_intr_pm records a #GP(13, vec*8+2) here when a CPL3
 * software INT n hits a present gate whose DPL < CPL (the Windows-enhanced DPMI/
 * KRNL386 fault-reflection path).  ih_int_vec reflects it in-jit; 0 = none. */
extern UINT8  g_pm_gate_fault_vec;
extern UINT16 g_pm_gate_fault_err;

/* VME software-INT-n redirection outcome (Bochs vm8086.cc v86_redirect_interrupt). */
typedef enum {
    V86RED_DONE,        /* redirected + delivered transparently in V86 (bit clear) */
    V86RED_TO_MONITOR,  /* not redirected, IOPL==3 -> ordinary IDT delivery */
    V86RED_GP,          /* #GP(0): TSS too small, or bit set with IOPL<3          */
    V86RED_FALLBACK,    /* unmodeled edge (paged-absent / page-split) -> VM        */
} v86red_res_t;
v86red_res_t jit_v86_redirect_intr(vcpu_t *v, jit_cpu_t *c, UINT8 vec);

/* ── DSL 인수의 «선언» 과 «바이트열» — 두 TU(jit.c · handlers.c)가 함께 본다 (H1) ──
 *
 * ★★**구멍이 아니다.**  구멍을 «채울 재료의 선언» 이다.  특수화된 소괄호 함수의
 *   인자 타입에 직접 대응하므로 **특수화마다 다르다**.
 * ★번호의 소유자는 `dsl/types.dsl` + `dsl/prelude.dsl` 하나뿐이다 —
 *   `build/dsl_sigvocab.inc`(`JED_FLD_*`·`JED_TY_*`).  0 = «선언 없음». */
typedef struct {
    UINT8 opnd;     /* 몇 번째 소괄호 인자에서 오나 */
    UINT8 field;    /* JED_FLD_* — 그 인자의 «어느 필드» 인가 */
    UINT8 type;     /* JED_TY_*  — 그 값이 실려 오는 «그릇» */
    /* ★그 값이 «인수 바이트열» 의 어디에 담기나 — 선언 순서로 빽빽이. */
    UINT8 off;
} jlink_var_t;

#define JLINK_MAX_OPND   3u     /* 소괄호 인자 상한 */
#define JLINK_MAX_ARGB   32u    /* 인수 바이트열의 상한 */
#define JLINK_OFF_NONE   0xFFu  /* 「선언에 없다」 — 0 은 «첫 바이트» 다 */
/* ★«고정 색인» 의 암묵 자리 — `fixed<w>(idx)` (mul 의 EAX/EDX, mul1b 의 AL/AX).  재료의 오프셋을
 *   **상수 색인 표식**(`JLINK_OFF_FIXED0 + idx`)으로 적는다; regmap 이 그 범위를 보고 색인을 쓴다. */
#define JLINK_OFF_FIXED0 0xF0u

/* ================================================================== */
/* jit/handlers.c — scalar op leaves + jit_scalar_entry (split #4)      */
/* ================================================================== */

/* Operand / stack / exec helpers + the few handlers the JIT emit bakes directly. */
/* «필드 받는» core 둘 — 그릇 판(`_j`)이 그 어댑터다 (규칙은 한 벌). */
UINT64  lmem_off_f(jit_cpu_t *c, UINT8 base_slot, UINT8 base_w,
                   UINT8 index_slot, UINT8 index_w, UINT8 scale,
                   INT64 disp, UINT8 addr32);

/* ── ★그릇에서 오프셋을 «센다» — 정의 한 벌 (`handlers.c` 와 `fpu.c` 가 같이 쓴다) ──
 *
 * `jea_t` 는 `shift`(로그)를 싣고 `lmem_off_f` 는 `scale`(곱수)을 받는다 — 변환이
 * 이 한 줄이다.  ★「값에 달린 주소」(§②③)는 더할 값을 `disp` 에 접는다: 정본
 * `ih_bt_family` 의 `ml.disp += byte_disp` 와 «같은 규칙» 이고, 접으면 주소 크기
 * 마스킹이 덧셈 «뒤» 에 걸린다 (addr16 이 64 K 를 감는다).
 * ★느린 겹과 x87 staging 만 이것을 쓴다 — 빠른 경로는 호스트 명령 한 줄로 더한다. */
/* ★★«스택 접근» 의 그릇: `a32 == JEA_A32_STACK` 이면 주소 크기가 **SS.D(런타임)** 다.
 *   push/pop 의 잔류 사본이 겹 대신 접근 구멍(빠른 TLB 꼬리)으로 스택을 만질 때 쓴다 — SS.D 는
 *   블록 키에 없는 런타임 사실이라(`jit_helper_push` 주석) 그릇에 굳힐 수 없고, 느린 겹이 여기서
 *   다시 센다.  base 폭도 같이 따른다 (ESP 의 16/32 비트 접기). */
#define JEA_A32_STACK 2u
static inline UINT64 lmem_off_j_add(jit_cpu_t *c, const jea_t *j, UINT32 add)
{
    UINT8 a32 = j->a32, bw = j->base_w;
    if (a32 == JEA_A32_STACK) { a32 = (UINT8)(vm_seg_is_32bit(c->seg[VM_SEG_SS]) ? 1u : 0u); bw = a32 ? 4u : 2u; }
    return lmem_off_f(c, j->base, bw, j->index, j->index_w,
                      (UINT8)(1u << j->shift), j->disp + (INT64)(INT32)add, a32);
}
static inline UINT64 lmem_off_j(jit_cpu_t *c, const jea_t *j)
{
    return lmem_off_j_add(c, j, 0u);
}
BOOLEAN lmem_ea_o(jit_cpu_t *c, UINT8 seg_idx, UINT32 width, UINT64 off,
                  BOOLEAN is_write, UINT32 *gpa, UINT32 *wout);
/* §rmw-intent — RMW 목적지의 읽기는 «쓰기 의도» 로 발급한다 (실리콘이 그렇게 한다).  wr=TRUE 면
 * 세그먼트·페이지 검사가 쓰기 권한을 요구해 폴트가 읽기 전에 나고, A 도 안 선다. */
/* ★★본문은 core 하나, 입구가 표현마다 하나다.  core 가 받는 셋은
 *   «세그먼트 · 폭 · 이미 계산된 오프셋» 이라 주소 «필드» 가 여기 없다. */
BOOLEAN lmem_get_core(jit_cpu_t *c, UINT8 seg, UINT32 w, UINT64 off,
                      UINT64 *out, BOOLEAN wr);
BOOLEAN lmem_put_core(jit_cpu_t *c, UINT8 seg, UINT32 w, UINT64 off, UINT64 val);
BOOLEAN lmem_get_ij(jit_cpu_t *c, const jea_t *j, UINT64 *out, BOOLEAN wr);
/* ★「값에 달린 주소」(§②③) — 느린 겹만 쓴다.  `add` 는 **값**(호스트 레지스터
 *   번호가 아니다) 이고 오프셋 산술의 `disp` 에 접힌다. */
BOOLEAN lmem_get_ij_add(jit_cpu_t *c, const jea_t *j, UINT64 *out, BOOLEAN wr,
                        UINT32 add);
BOOLEAN lmem_ea_j  (jit_cpu_t *c, const jea_t *j, BOOLEAN is_write,
                    UINT32 *gpa, UINT32 *width);
BOOLEAN lmem_get_j (jit_cpu_t *c, const jea_t *j, UINT64 *out);
BOOLEAN lmem_put_j (jit_cpu_t *c, const jea_t *j, UINT64 val);
BOOLEAN lmem_get_j_add(jit_cpu_t *c, const jea_t *j, UINT64 *out, UINT32 add);
BOOLEAN lmem_put_j_add(jit_cpu_t *c, const jea_t *j, UINT64 val, UINT32 add);
void    set_branch_rip(jit_cpu_t *c, BOOLEAN is32, UINT64 target);
BOOLEAN stack_write(jit_cpu_t *c, UINT64 off, UINT32 w, UINT64 val);
BOOLEAN stack_read(jit_cpu_t *c, UINT64 off, UINT32 w, UINT64 *out);
BOOLEAN stack_probe(jit_cpu_t *c, UINT64 off, UINT32 w);
BOOLEAN stack_probe_quiet(jit_cpu_t *c, UINT64 off, UINT32 w);  /* §ss-limit — no pm_fault (intr_pm) */
BOOLEAN stack_frame_phys(jit_cpu_t *c, UINT64 off, UINT32 len, UINT32 elem, UINT64 spmask, UINT32 *phys);  /* §frame-once — 프레임 한 번에 (FALSE = 슬롯 길) */
BOOLEAN ac_misaligned(jit_cpu_t *c, UINT32 lin, UINT32 w);   /* #AC predicate (CPL3+AM+AC+misalign) */
void    advance_rip_s(jit_cpu_t *c, UINT8 ilen, UINT8 mode);
/* JIT 이 스스로 낼 동기 폴트를 «예약» 한다 — executor 의 `jit_deliver_pending` 이
 * 리얼 모드 IVT / PM·V86 게이트로 전달한다.  VM 재실행이 아니다. */
JIT_ABI void    jit_raise_fault(UINT8 vec, INT32 err);
/* ★INS/OUTS 의 «한 원소» — 끝점 해결 + `ioport_dispatch` + 누산기 규율 한 벌.
 * `strp` = 슬롯 | 주소크기 | 세그먼트 (링커의 `JLINK_STR_PACK` 과 같은 인코딩).
 * FALSE = 끝점을 못 풀었다 → 부르는 쪽이 폴백한다. */
JIT_ABI BOOLEAN jit_helper_strio_in_elem(jit_cpu_t *c, UINT32 flags);
JIT_ABI BOOLEAN jit_helper_strio_out_elem(jit_cpu_t *c, UINT32 flags, UINT32 seg);
/* ── ★★x87 «제어» 의 겹 ──────────────────────────────────────────────────────
 *
 * 답이 **셋**이다 — `JIT_X87CTL_*`.  0 이면 결과가 `g_dsl_res2[0]` 에 있다.
 * ★규칙도 게이트도 `fpu.c` 한 벌이다 — 번역 코드는 「0 이 아니면 나간다」만 한다. */
#define JIT_X87CTL_GO     0u   /* 진행 — 결과는 g_dsl_res2[0] */
#define JIT_X87CTL_FAULT  1u   /* #NM 을 «예약했다» (jit_raise_fault) */
#define JIT_X87CTL_BAIL   2u   /* 못 냈다 — 부르는 쪽이 나간다 */
extern UINT64 g_dsl_res2[2];   /* «얼굴» 이 결과를 두는 자리 (handlers.c) */
JIT_ABI UINT32  jit_helper_x87_stcw(jit_cpu_t *c);
JIT_ABI UINT32  jit_helper_x87_stsw(jit_cpu_t *c);
/* ★자리도 결과도 «없는» 둘 (FNCLEX · FWAIT).  CW 를 안 쓰므로 언마스크 토글을 못 밟는다
 * (그 축은 아래 `FNINIT`/`FLDCW` 의 것). */
JIT_ABI UINT32  jit_helper_x87_clex(jit_cpu_t *c);
JIT_ABI UINT32  jit_helper_x87_nop(jit_cpu_t *c);    /* FSETPM/FENI/FDISI — 게이트만 (387+ 무동작) */
JIT_ABI UINT32  jit_helper_x87_wait(jit_cpu_t *c);
/* ★CW 를 «쓰는» 둘 (FLDCW · FNINIT).  「이 명령이 블록을 끝낸다」는 겹이 아니라 디코더가
 * 진다 (`fx->ends_soft`) — 토글이 블록 캐시를 비우기 때문이다 (`fpu.c` 머리말). */
JIT_ABI UINT32  jit_helper_x87_ldcw(jit_cpu_t *c, UINT64 cw);
JIT_ABI UINT32  jit_helper_x87_init(jit_cpu_t *c);
/* ★CR 쓰기의 «자원» 쪽 (handlers.c `cr_store`).  (CR 번호, 값). */
JIT_ABI UINT64  jit_helper_wrcr(jit_cpu_t *c, UINT64 n, UINT64 v, UINT32 w);
/* ★§loop-self — `loop $` 접기 (run.c).  (카운터) → 남은 카운터. */
JIT_ABI UINT64  jit_helper_spin_loop(jit_cpu_t *c, UINT64 cx, UINT32 w);
/* ★번역 코드가 부르는 손 겹 — 숨은 상태·세그먼트 적재 (handlers.c 가 include 하는
 * `jit_helper_prim.inc`).  «값» 은 RAX 로. */
JIT_ABI BOOLEAN jit_helper_cpuid(jit_cpu_t *c, UINT32 w);
JIT_ABI UINT32  jit_helper_segload(jit_cpu_t *c, int sg, UINT16 sel);
/* ★TSC·MSR 의 «자원» 쪽 (handlers.c).  FALSE = 이 층은 모른다 → bail. */
JIT_ABI BOOLEAN jit_helper_rdmsr(jit_cpu_t *c, UINT32 w);
JIT_ABI BOOLEAN jit_helper_wrmsr(jit_cpu_t *c, UINT32 w);
JIT_ABI BOOLEAN jit_helper_rdtsc(jit_cpu_t *c, UINT32 w);
/* ★기술자 부류 — LLDT/LTR · LAR/LSL (handlers.c).  `bails` 는 BOOLEAN(FALSE = 물러남);
 * LAR/LSL 의 값은 얼굴(`g_dsl_res2[0]`)로. */
JIT_ABI BOOLEAN jit_helper_lldt(jit_cpu_t *c, UINT64 sel, UINT32 w);
JIT_ABI BOOLEAN jit_helper_ltr (jit_cpu_t *c, UINT64 sel, UINT32 w);
JIT_ABI BOOLEAN jit_helper_lar (jit_cpu_t *c, UINT64 sel, UINT32 w);
JIT_ABI BOOLEAN jit_helper_lsl (jit_cpu_t *c, UINT64 sel, UINT32 w);
JIT_ABI BOOLEAN jit_helper_verr(jit_cpu_t *c, UINT64 sel, UINT32 w);
JIT_ABI BOOLEAN jit_helper_verw(jit_cpu_t *c, UINT64 sel, UINT32 w);
/* ★ENTER 의 «규칙» 쪽 (handlers.c `enter_frame`).  FALSE = 스택 폴트 → bail. */
JIT_ABI BOOLEAN jit_helper_enter(jit_cpu_t *c, UINT64 alloc, UINT64 level, UINT32 w);
/* ★INVLPG · DR 읽기/쓰기 (handlers.c).  DR 은 별칭이 #UD 면 FALSE → bail. */
JIT_ABI UINT64  jit_helper_invlpg(jit_cpu_t *c, UINT32 lin, UINT32 w);
JIT_ABI BOOLEAN jit_helper_rddr(jit_cpu_t *c, UINT64 n, UINT32 w);
JIT_ABI BOOLEAN jit_helper_wrdr(jit_cpu_t *c, UINT64 n, UINT64 v, UINT32 w);
/* ★종결자의 겹 (handlers.c · `flow.dsl` — rip 은 값이다).  FALSE = 물러남; 새 rip 은 얼굴(`g_dsl_res2[0]`). */
JIT_ABI BOOLEAN jit_helper_swint (jit_cpu_t *c, UINT64 i, UINT64 next, UINT32 w);
JIT_ABI BOOLEAN jit_helper_iret  (jit_cpu_t *c, UINT64 i, UINT64 next, UINT32 w);
JIT_ABI BOOLEAN jit_helper_rsm   (jit_cpu_t *c, UINT64 i, UINT64 next, UINT32 w);
JIT_ABI BOOLEAN jit_helper_retf  (jit_cpu_t *c, UINT64 i, UINT64 next, UINT32 w);
/* ★③ HLT 의 겹 (run.c) — «기다리는 일» 이 안에 있다.  깨면 얼굴 = next, 물러나면 FALSE
 *   (이유는 `jit_request_exit` 로).  같은 얼굴 계약. */
JIT_ABI BOOLEAN jit_helper_hlt   (jit_cpu_t *c, UINT64 next, UINT32 w);
/* ★DSL `trace(…)` (디버깅) — 번역 코드가 심는 로그 겹.  값 셋은 규약
 *   레지스터로 온다.  `JIT_DSL_TRACE=<파일>` 이 없으면 아무것도 안 한다. */
void jit_dsl_trace(jit_cpu_t *c, UINT32 id, UINT32 n, UINT64 v0, UINT64 v1, UINT64 v2);
JIT_ABI BOOLEAN jit_helper_callf (jit_cpu_t *c, UINT64 p, UINT64 s, UINT64 next, UINT32 w);   /* p = off · s = sel | ilen<<16 */
JIT_ABI BOOLEAN jit_helper_jmpf  (jit_cpu_t *c, UINT64 p, UINT64 s, UINT64 next, UINT32 w);
JIT_ABI BOOLEAN jit_helper_callfi(jit_cpu_t *c, UINT64 p, UINT64 i, UINT64 next, UINT32 w);
JIT_ABI BOOLEAN jit_helper_jmpfi (jit_cpu_t *c, UINT64 p, UINT64 i, UINT64 next, UINT32 w);
/* ── ★«움직이는 자리» 의 굳은 사실 한 바이트 (레시피 7·8) ─────────────────
 *
 * 인덱스 슬롯(3 비트) · 주소 크기(1) · 세그먼트(3).  ★인코딩을 **여기 한 곳에만**
 * 적는다 — 생성물(`EmBackend.str_pack`)·해결자(`jit_link.inc`)·«런» 의 겹
 * (`handlers.c`)이 같은 매크로를 쓴다. */
#define JLINK_STR_PACK(slot, a32, seg) \
    ((UINT8)(((slot) & 7u) | (((a32) ? 1u : 0u) << 3) | (((seg) & 7u) << 4)))
#define JLINK_STR_SLOT(p)  ((UINT8)((p) & 7u))
#define JLINK_STR_A32(p)   ((UINT8)(((p) >> 3) & 1u))
#define JLINK_STR_SEG(p)   ((UINT8)(((p) >> 4) & 7u))
/* ★잔류 사본의 «움직이는 자리».  `strp` 는 슬롯(0-2)·a32(3)·세그(4-6)
 * 로 비트 7 이 남는다 → 잔류 플래그.  해결자(recipe 7/8)가 이 비트면 EA base(SI/DI)를
 * 파일이 아니라 집에서 읽고(`jit_emit_res_ea_head`) 꼬리를 잔류로 낸다. */
#define JLINK_STR_RES      0x80u
#define JLINK_STR_ISRES(p) (((p) & JLINK_STR_RES) != 0u)

/* ★★«런» 의 겹 — 번역 코드가 부르는 얼굴.  규칙은 `handlers.c` 의
 * `str_token`/`str_tok_*` 한 벌이고 여기는 **부르는 자리**다.
 * `wflags` = 폭 | (쓰기 << 3) | (장치런 허용 << 4) · `strp` = `JLINK_STR_PACK`.
 * ★해결이 «원소 수» 를 값으로 낸다 (0 = 못 접었다) — 그래서 번역 코드는 `str_tok_t`
 *   의 칸을 하나도 안 짚고, 이 TU 는 그 «크기» 만 안다 (`jit_vcpu_t.runtok`). */
JIT_ABI UINT64  jit_helper_str_token(jit_cpu_t *c, UINT32 strp, UINT32 seg,
                             UINT32 wflags, UINT64 want, void *tok);
JIT_ABI UINT64  jit_helper_str_token_against(jit_cpu_t *c, UINT32 strp, UINT32 seg,
                                     UINT32 wflags, const void *against, void *tok);
JIT_ABI BOOLEAN jit_helper_str_fill(void *tok, UINT32 wflags, UINT64 n, UINT64 val);
JIT_ABI BOOLEAN jit_helper_str_copy(void *dst, const void *src, UINT32 wflags, UINT64 n);
JIT_ABI void    jit_helper_str_commit(void *tok, UINT32 wflags, UINT64 n);
/* ★§bulk — 측정+실행+마감 융합 (movs copy shape).  `n = bulk_run(f, elems((dst,src),cx), ±w)`
 *   의 C 얼굴 — 옛 token/against/copy/commit 3 겹을 한 호출로.  순방향 전용(역방향은 0 반환→
 *   원소 경로).  wflags = esz|(wr<<3)|(devrun<<4)|(dir<<5).  반환 = 접은 수(0=못 접음). */
JIT_ABI UINT64  jit_helper_bulk_copy(jit_cpu_t *c, UINT32 dst_strp, UINT32 src_strp,
                             UINT32 src_seg, UINT32 wflags, UINT64 cx);
/* §bulk fill(stos) — 자리 하나를 누산기(gpr[0])로.  순방향 전용(역방향 0 반환). */
JIT_ABI UINT64  jit_helper_bulk_fill(jit_cpu_t *c, UINT32 dst_strp, UINT32 wflags, UINT64 cx);
/* §bulk last(lods) — src 런의 마지막 원소를 누산기(gpr[0])로.  읽기전용·순방향 전용. */
JIT_ABI UINT64  jit_helper_bulk_last(jit_cpu_t *c, UINT32 src_strp, UINT32 src_seg,
                             UINT32 wflags, UINT64 cx);
/* §bulk scan(cmps/scas) — REPE/REPNE, cont=wflags 비트6.  flags(a-b) 반복, 종료까지의 수 반환. */
JIT_ABI UINT64  jit_helper_bulk_cmps(jit_cpu_t *c, UINT32 src_strp, UINT32 src_seg,
                             UINT32 dst_strp, UINT32 wflags, UINT64 cx);
JIT_ABI UINT64  jit_helper_bulk_scas(jit_cpu_t *c, UINT32 mem_strp, UINT32 wflags, UINT64 cx);
/* §bulk port(ins/outs) — mem 런과 포트(DX) 사이 전송.  is_in=wflags 비트3.  순방향 전용. */
JIT_ABI UINT64  jit_helper_bulk_port(jit_cpu_t *c, UINT32 mem_strp, UINT32 mem_seg,
                             UINT32 wflags, UINT64 cx);
/* ★«scan»(REPE/REPNE CMPS/SCAS) · «last»(REP LODS) — R3.  wflags 비트 5 = ZF 로 계속. */
JIT_ABI UINT64  jit_helper_str_scan(jit_cpu_t *c, const void *ltok, const void *rtok,
                            UINT32 wflags, UINT64 val, UINT64 n);
JIT_ABI UINT64  jit_helper_str_last(const void *tok, UINT32 wflags, UINT64 n);
/* ★«포트 런» (REP INS/OUTS) — 토큰 위에서 원소 순서대로 `ioport_dispatch`.
 *   방향 = `wflags` 의 쓰기 비트.  0 = 못 접었다(#GP(IOPL) · 장치 목적지), 아무것도 안 쳤다. */
JIT_ABI UINT32  jit_helper_strio_run(jit_cpu_t *c, void *tok, UINT32 wflags, UINT64 n);
void    jit_io_pace(jit_cpu_t *c, UINT16 port, UINT64 t0, UINT32 pace_ns, UINT32 elems);
/* ★§pacer — 사이클 장부 (docs/cpu/DESIGN-PACER.md).  끄면(JIT_PACE 없음) 아무것도 안 한다.
 *   `ev` = cpu_timing_ev_t (guest/cpu/x86/timing/cpu_timing.h) · ns = 버스·장치 시간 (§5.3). */
UINT8   jit_pace_mode(void);
BOOLEAN jit_pace_paced(void);
BOOLEAN jit_pace_g_ledger(void);   /* §mode-g — G 가 장부 (JIT_PACE 4·5 · 실행 모드 HYBRID 가 아님) */
UINT64  jit_pace_rep_cap(jit_cpu_t *c, UINT32 ev, UINT32 extra_ns, UINT32 extra_cyc, UINT64 cx);   /* §pacer — REP 런을 예산에서 자른다 */
void    jit_pace_rep_end(jit_cpu_t *c);
UINT64  jit_gtime_idle(jit_cpu_t *c);   /* §pacer 2 안 — HLT: 만기 발화 후 0, 아니면 기다릴 ns */
void    jit_pace_ev(jit_cpu_t *c, UINT32 ev, UINT64 count);
void    jit_pace_ns(jit_cpu_t *c, UINT64 ns);
void    jit_pace_mmio_hook(UINT32 cycles);
extern INT64  g_pace_rep_neg[7];            /* §short-rep — REP 원소 하나의 비용 (음수 · 페이서 꺼짐 = 0) — DSL `pace_rep` 가 읽는다 (jit.c) */
extern UINT64 g_pace_cat[4];                 /* §pacer 보고 — 항목별 합 (jit.c) */   /* mmio.c 의 g_mmio_pace_hook — 상주 엔진의 예산에서 뺀다 */
step_res_t ih_callf(jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, UINT16 fsel, UINT32 foff);
step_res_t ih_jmpf (jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, UINT16 fsel, UINT32 foff);
step_res_t ih_retf (jit_cpu_t *c, UINT8 ilen, UINT8 mode, UINT8 opw, BOOLEAN has_adj, UINT16 adj);

/* Defined in jit.c (run / region-C PM walk — move in #5/#6); called by handlers. */
void    jit_deliver_irq(jit_cpu_t *c, UINT8 vec);
void    jit_deliver_irq_sw(jit_cpu_t *c, UINT8 vec);   /* INT n — 실모드 (§pacer 사건 비용이 다르다) */
BOOLEAN jit_try_e9_marker(BOOLEAN is_imm_port);
/* ★장치 포트 전송.  ★**누산기는 이 함수가 만지지 않는다** — `ioport_dispatch` 가
 * 만진다: JIT 경로의 `set_rax`/`get_rax` 는 `c->gpr[0]` 의 별칭이다.  ∴ DSL 이 낸
 * 헬퍼도 이 함수를 «부르기만» 하고 누산기를 따로 쓰지 않는다 (누산기는 `ioport_dispatch` 가 만진다).
 *   flags = size | (is_in << 8) | (imm_port << 9) */
JIT_ABI void jit_helper_inout(jit_cpu_t *c, UINT32 port, UINT32 flags);
pmseg_res_t pm_seg_walk_data(jit_cpu_t *c, UINT16 sel, vm_seg_t *out, UINT8 cpl);
pmseg_res_t pm_seg_walk_code(jit_cpu_t *c, UINT16 sel, vm_seg_t *out, UINT8 *dpl_out);
pmseg_res_t pm_check_cs(jit_cpu_t *c, UINT16 sel, UINT8 check_rpl, UINT8 check_cpl, vm_seg_t *out, UINT8 *dpl_out);
pmseg_res_t pm_check_ss(jit_cpu_t *c, UINT16 sel, UINT8 effcpl, vm_seg_t *out);
pmseg_res_t load_seg_protected_ex(jit_cpu_t *c, int s, UINT16 sel);
/* §tss-switch (handlers.c) — 하드웨어 태스크 스위치.  source: 0 JMP · 1 CALL · 2 IRET · 3 INT. */
step_res_t tss_switch(jit_cpu_t *c, UINT16 sel, const UINT8 d[8], int source, UINT32 ret_eip, BOOLEAN push_err, UINT32 errcode);
BOOLEAN tss_ring0_stack32(jit_cpu_t *c, UINT16 *ss0, UINT32 *esp0);
BOOLEAN tss_ring0_stack_any(jit_cpu_t *c, UINT16 *ss0, UINT32 *esp0);
BOOLEAN io_port_gp(jit_cpu_t *c, UINT16 port, UINT32 size);   /* axis-5: I/O #GP(0) at CPL>IOPL (TSS IOPB) */

/* far-branch / seg-load reason bits (g_fb_mask) — shared handlers<->run. */
#define FB_IRET     1u   /* IRET/IRETD */
#define FB_INTN     2u   /* INT imm8 */
#define FB_FAR      4u   /* far JMP/CALL/RET */
#define FB_SEGLOAD  8u   /* segment-register loads (MOV/POP Sreg, LDS/LES/...) */

/* dcache flush + IRQ-debug recorder (defined in jit.c run/dcache region;
 * called by handlers). */
void dcache_flush(void);
/* JIT_STATS 가 켜졌나 — 발화 계수기의 로그가 이 뒤에 산다 (계수는 늘 돈다). */
BOOLEAN jit_stats_on(void);
const UINT64 *jit_fam_counts(void);   /* §fam-count — 상주 JIT cpu 의 케이스 칸 (run.c) */
BOOLEAN jit_stats_fire_on(void);   /* JIT_STATS=fire — 발화 이정표 (10 의 거듭제곱) */
UINT64  jit_stats_ring0_period_s(void);  /* JIT_STATS=ring0[:<초>] — 0 = 끔 (ring0.c r0_report) */
/* ★진단 로그 게이트 — JIT_STATS(=g_jit_stats) 일 때만 찍는다 (기본 조용).  do-while
 *   이라 if/else 안에서도 안전.  진짜 경고/에러는 이걸 «안» 쓴다. */
#define JLOGF(...) do { if (jit_stats_on()) serial_printf(__VA_ARGS__); } while (0)
#define JLOGS(s_)  do { if (jit_stats_on()) serial_print(s_); } while (0)
void irqdbg_rec(UINT8 kind, UINT8 vec, UINT16 aux, UINT32 fcs, UINT32 fip, UINT32 tcs, UINT32 tip);

/* Shared run/markverify + descriptor-dirty + burst-CR state written by handlers,
 * read by the oracle / run loop / store-cpu (defined in jit.c; de-static'd). */
extern UINT64  g_undef_flags;
extern UINT32  g_mv_lastcnt, g_mv_lastimm;
extern BOOLEAN g_dtr_dirty, g_ldttr_dirty;
extern UINT64  g_dc_last_cr3, g_dc_last_cr0, g_dc_last_cr4;
extern UINT32  g_fb_mask;
extern BOOLEAN g_gap_log;

/* ================================================================== */
/* jit/jit.c — basic-block JIT machinery (split #5)                     */
/* ================================================================== */

/* 128-byte line geometry (`g_dc_maxline` = RAM 줄 수 · 블록의 `nlines`). */
#define DC_LINE_SHIFT  7u
#define DC_LINE_SIZE   (1u << DC_LINE_SHIFT)

/* Run-state the JIT machinery reads (defined in jit.c run-state; de-static'd).
 * g_jit_exit / g_dc_maxline already have external linkage (extern / command.h). */
extern UINT32          g_dc_gen;
/* Bisection budget (§xcount, run.c) — «JIT 으로 N 명령, 그 다음부터 영구 HV».  하나뿐이다: 옛
 * NOCHAIN 이분(체이닝만 끄는 변종)은 2026-09-21 사용자 결정으로 걷었다 — 체인 인라이닝 뒤엔 «체인
 * 끊기» 의 계약(직접 링크만? 블록 안 되돌기도?)이 서지 않아 도구로서 뜻이 없어졌다. */
extern UINT64          g_bisect_budget, g_budget_left;
extern BOOLEAN         g_bisect_done;   /* handoff taken */
extern volatile int    g_jit_exit;
extern volatile int    g_jit_side_exit;
extern volatile UINT32 g_xcount_arm32;   /* §xcount-again — `again` 이 dword 로 묻는다 */
extern int             g_last_mnemonic;

/* Defined in jit/jit.c; called by jit_run / dcache_flush (jit.c). */
void       jit_flush_all(void);
/* ★★`ce` 를 받는다 — 누수 줄이 «어느 폼» 인지 말해야 한다 (2026-09-10).
 *   그 답을 일회성 패치로만 얻던 자리이고, 그래서 코드 주석이 틀린 채 오래 살았다. */
void       jit_ensure(void);
step_res_t jit_run_block(vcpu_t *v, jit_cpu_t *c, BOOLEAN *irq_armed, BOOLEAN intr_win, UINTN *ninsn_out);
step_res_t jit_step_one(vcpu_t *v, jit_cpu_t *c, BOOLEAN tf_armed, UINT32 *done_out);
extern BOOLEAN g_jit_on;
extern UINT64  g_jit_cyc_native, g_jit_cyc_xlate;
/* xlate sub-attribution — run.c's [jit-speed] line prints these, so they
 * cannot be static in jit.c (JIT_SPEEDTEST failed to link for that reason). */
extern UINT64  g_jit_cyc_decode, g_jit_cyc_emit, g_jit_cyc_place;

/* Defined in jit.c (run loop); called by jit/jit.c (jit_run_block chain). */
void jit_service_exit_request(vcpu_t *v, jit_cpu_t *c, BOOLEAN *irq_armed, BOOLEAN intr_win, BOOLEAN deliver_irq);

/* ================================================================== */
/* markverify <-> run seam (split #7 — the diff oracle moved to        */
/* guest/cpu/x86/markverify.c; algorithm + 0xE9 port contract unchanged)*/
/* ================================================================== */

/* JIT-backend state seam: defined in run.c, used by markverify.c to marshal the
 * jit register file <-> the live HW backend (VMCB) across the diff legs. */
void jit_store_cpu(vcpu_t *v, const jit_cpu_t *c);
void jit_load_cpu (vcpu_t *v, jit_cpu_t *c);
extern const vm_ops_t *g_hw_ops;
/* §msr-handoff (run.c) — the JIT's copy of the backend's MSRs.  TRUE = index is in the copy. */
BOOLEAN jit_msr_read(UINT32 index, UINT64 *value);
BOOLEAN jit_msr_write(UINT32 index, UINT64 value);          /* underlying HW backend (delegation)   */

/* Shift that places a descriptor's upper flag nibble into vm_seg_t.attrib.
 *
 * The nibble is [G,D/B,L,AVL] (flags>>4), so D/B lands at fsh+2 -- which MUST
 * be the bit the reader looks at.  The reader is vm_seg_is_32bit(), and it uses
 * the position the backend publishes as vm_ops.seg_db_bit.  So derive the shift
 * from that same number instead of picking it independently.
 *
 * This used to be `vm_get_vendor() == CPU_VENDOR_AMD ? 8 : 12` -- the HOST cpu's
 * vendor, which made sense on bare metal where attrib was the hardware's own
 * VMCB/VMCS encoding.  Under KVM it is not: kvm.c normalises every segment to
 * VMCB packing (seg_db_bit = 10) regardless of host vendor.  On an Intel host
 * the walk therefore wrote D/B at bit 14 while the reader looked at bit 10, so
 * a 32-bit code segment came back as 16-bit: SeaBIOS's jump into protected mode
 * "succeeded" with the right base/limit, then every following block was decoded
 * 16-bit and the guest executed garbage.  AMD hosts happened to agree, which is
 * why it only ever showed up on the other machine. */
static inline UINT32 seg_attrib_flag_shift(void)
{
    return g_hw_ops ? (UINT32)g_hw_ops->seg_db_bit - 2u : 8u;
}
extern jit_cpu_t   *g_jit_active_c; /* live register file while jit active */

/* Oracle <-> run-loop hook: defined in markverify.c, read/called by jit_run. */
extern UINT8        g_markverify;         /* sweep diff armed? (hot-loop gate)    */
extern volatile int g_verify_marker;      /* 0 none / 1 START / 2 END             */

#endif /* GUEST_CPU_X86_JIT_INTERNAL_H */

/* Set by lmem_put to the physical range it just wrote (self-modifying block guard; see jit.c
 * `selfmod_note`).  ★구간이다 — 첫 바이트만 보면 블록 머리 앞에서 시작해 블록 안으로 들어가는 저장을 놓친다.
 * 페이지를 걸친 저장(`lin_write_split`)은 물리 조각이 둘이라 둘째 조각을 따로 든다 (`len2` = 0 이면 없다). */
extern UINT32 g_last_store_gpa, g_last_store_len, g_last_store_gpa2, g_last_store_len2;
static inline void jit_last_store(UINT32 gpa, UINT32 len) { g_last_store_gpa = gpa; g_last_store_len = len; g_last_store_len2 = 0; }
/* ★§direct-write-note — 호스트 포인터로 «직접» 쓰는 경로가 깔때기 대신 부른다
 * (스탬프·자기수정 판정).  FALSE = 자기 수정, 호출처가 바일해야 한다.
 * 정의는 `jit.c` (`selfmod_note` 옆 — 규칙이 사는 자리). */
BOOLEAN jit_note_direct_write(UINT32 gpa, UINT32 len);
BOOLEAN jit_write_hits_cur_block(UINT32 gpa, UINT32 len);
void    jit_selfmod_mark(void);       /* jit.c — 쓴 뒤 판정이 자기 블록 적중을 알린다 */
BOOLEAN jit_selfmod_pending(void);   /* jit.c — 포인터 먼저 쓰기의 자기 수정 (쓰기 전 판정) */
BOOLEAN jit_sg_write_after(UINT32 gpa);                           /* jit.c — §smc-guard 강제 보호 페이지: staging 으로 */
