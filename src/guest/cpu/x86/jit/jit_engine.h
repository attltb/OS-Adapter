/*
 * guest/cpu/x86/jit/jit_engine.h — VM ↔ JIT engine interface: the mode
 * switch, the cached CPU state (jit_cpu_t) and the JIT's public entry points.
 *
 * An instruction the JIT cannot run takes the fallback path (log CS:RIP +
 * opcode as [jit-gap], one VM step) — the gap-finder that tells which
 * instructions still leave the JIT.
 *
 * The JIT operates on a cached jit_cpu_t, loaded from VMCS/VMCB
 * once on entry and written back once on exit, so it never pays a
 * per-instruction VMREAD/VMWRITE (catastrophic under nested virt, costly on
 * bare metal).  Fields NOT cached here stay live in VMCS/VMCB and are
 * untouched across a transition, so the round-trip is a no-op for them.
 */
#pragma once
#include "vm.h"

typedef enum { VM_EXEC_NATIVE = 0, VM_EXEC_JIT } vm_exec_mode_t;

struct vcpu;

/* §fam-count — 성능 케이스 = 족(0 = 미분류) × 형태 (메모리 인수 없음 ·
 * 메모리 읽기 · 메모리 쓰기 · x87 포인터 · 메모리 읽기+쓰기), 칸 = 케이스 × 모드 4 (리얼 · V86 · PM16 · PM32).  jit.c §fam-count. */
#define JFAM_FAMS  64
#define JFAM_FORMS 5
#define JFAM_CASES (JFAM_FAMS * JFAM_FORMS)
/* 미분류 명령은 오피코드 키로 가른다: 1 바이트 256 + `0F` 256, 그룹 명령이면 × modrm.reg 8.
 * 케이스 번호 = JFAM_CASES + 키 (jit.c §fam-unk). */
#define JFAM_UNK_KEYS (512 * 8)
/* 경로 사건 «블록 진입» (§perf-cases) — 블록 머리가 실행된 횟수.  블록 안 되돌기는 머리를 안 지나므로 안 센다:
 * 드라이버·체인·엣지로 «들어온» 횟수다.  명령 케이스와 같은 칸 배열의 맨 끝 한 케이스. */
#define JFAM_BLK_CASE (JFAM_CASES + JFAM_UNK_KEYS)
#define JFAM_SLOTS ((JFAM_CASES + JFAM_UNK_KEYS + 1) * 4)

typedef struct {
    UINT64   gpr[8];     /* x86 reg order: AX,CX,DX,BX,SP,BP,SI,DI */
    UINT64   rip;
    UINT64   rflags;
    vm_seg_t seg[6];     /* ES,CS,SS,DS,FS,GS (VM_SEG_ES..VM_SEG_GS) */
    vm_seg_t gdtr, ldtr; /* descriptor-table walk (PM seg load); SLDT reads
                          * ldtr.selector */
    vm_seg_t idtr;       /* IDT base/limit — PM interrupt/INT n gate vectoring */
    vm_seg_t tr;         /* Task Register cache — STR reads .selector; V86/ring-
                          * change vectoring reads SS0:ESP0 from the TSS (.base) */
    UINT64   cr0, cr3, cr4;
    UINT64   cr2;        /* #PF faulting linear address — written by the in-jit
                          * page-fault delivery (xlate_data), read by a guest #PF
                          * handler's MOV r32,CR2.  Loaded/stored with the other CRs. */
    UINT8    cpl;        /* tracked current privilege level — loaded from the VMCB
                          * (vcpu_cpl), updated only on ring-change transitions.
                          * NOT re-derived from CS.RPL: right after a real→PM
                          * switch (LMSW/MOV CR0 sets PE) the old real-mode CS
                          * selector's RPL bits are NOT the CPL — it stays the
                          * pre-switch CPL until a far transfer reloads CS. */
    UINT8    int_shadow; /* §2.6: STI/MOV-SS block IRQ for 1 instruction.  Used
                          * only by the (currently disabled) IRQ-delivery
                          * scaffold; not synced from VMCS yet. */
    /* ★★협조 엔진(하이퍼바이저 백엔드)의 핸들.  «엔진이 자기 보조 엔진을 안다» 는
     *   뜻이고, 그 이상은 아니다 (2026-09-06, 사용자 판단).
     *
     * 전에는 이것을 **핸들러 인자 `vcpu_t *v` 로** 날랐다.  그래서 우리 관할이 아닌
     * 백엔드 상태가 서명 70 벌과 호출 규약에 번져 있었다.  ★D/B 질의는 그 참조가
     * 아예 «필요 없었고»(→ `vm_seg_is_32bit(seg)` 로 정규화), 남는 것은 실제로
     * 협조가 드는 자리뿐이다: 폴트 전달(`pm_deliver_fault`/`pg_deliver_fault`),
     * 특권 #GP, DR, 그리고 [jit-gap] 에서 폴백할 엔진.  그건 «상태» 가 아니라
     * «상대» 라서 `c` 가 드는 것이 맞다. */
    struct vcpu *hv;
    /* ★★§mode-word — 블록 캐시의 «모드» = 바이트를 가르는 사실의 묶음 (2026-09-17, 사용자 결정).
     *   재료(CS.D · CR0.PE/AM · EFLAGS.VM/AC · CPL)를 디스패치마다 읽어 조합하지 않는다 —
     *   재료가 바뀔 수 있는 자리가 `jit_mode_dirty` 를 세우고(`flow_done`·`cr_store`·
     *   `jit_load_cpu`·체인 진입), `jit_run_one` 이 더러우면 한 번 다시 센다(`jit_mode_refresh`).
     *   체인 안의 블록은 값을 그대로 쓴다: 체인 계속(`chainable`)은 디코더가 «모드를 못 바꾸는
     *   블록» 이라고 보증한 것이고(POPF·IRET·INT·mov cr·lmsw 는 no_chain), 예외는 far 이동 헬퍼뿐
     *   이라 그것이 `flow_done` 에서 세운다.  JIT_STATS 는 매 디스패치 재계산과 대조해 어긋나면 죽인다. */
    UINT8    jit_mode;
    UINT8    jit_mode_dirty;
    /* ★§budget-bridge — 이분 예산의 «남은 명령 수» (2026-09-21, 사용자 설계).  JIT 이 명령마다
     *   브릿지(§ibridge 스텁 — jit.c `jit_build_ibridge`)에서 직접 깎고, 0 이면 그 명령 «앞» 에서 깨끗이 side-exit
     *   한다 → run.c 가 영구 HV 로 넘긴다.  게스트 상태가 아니다(스냅샷 밖).  맨 뒤 — JIT 오프셋 표. */
    UINT64   budget_left;
    /* ★★§seg-bounds — 세그먼트마다 «빠른 길이 허용되는 오프셋 구간» [lo, hi] (읽기 · 쓰기), 정본 `seg_access_vec` 의
     *   파생값.  `c->seg[s]` 의 속성·한계가 바뀌는 C 자리가 `jit_segfb_one` 으로 다시 세고, C→JIT 진입이 대조한다
     *   (`jit_segfb_stale`).  게스트 상태가 아니다(스냅샷 밖).  [s][0..3] = lo_r · hi_r · lo_w · hi_w. */
    UINT64   segfb[6][4];
    /* ★§mem-b — 스택 주소 폭의 시프트량 = SS.D ? 0 : 16 (`shlx`·`shrx` 로 SP 를 접는다).  `segfb` 와 같은 파생값·같은 자리에서 센다. */
    UINT32   ss_ash;
    /* ★§win-a — A 판(BMI2 없음) 머리의 SP 폭 고르기 칸: [0] = 32 비트 SP · [2] = 16 비트 SP — `ss_ash`(0/16)를 바이트 색인으로
     *   읽는다 (시프트 없이 · 플래그 무관).  [1] 은 띄움. */
    UINT64   sp_sel[3];
    /* ★§pacer — 게스트 사이클 장부 (docs/cpu/DESIGN-PACER.md §3 · §5).  블록이 떠날 때마다 CPU 모델의 타이밍 모듈이 번역 때
     *   매긴 출구 값이 여기 더해진다: 드라이버 홉 · C 직접 호출 · 링크 가능한 엣지 팔 · 블록 안 되돌기.  `JIT_PACE` 가 켜졌을
     *   때만 센다.  게스트 상태가 아니다(스냅샷 밖). */
    UINT64   cyc;
    /* ★§pacer — 남은 사이클 예산 (아래로 센다).  낸 코드·드라이버·C 의 청구는 전부 여기서 뺀다; 장부 `cyc` 는 C 가
     *   «무장한 값(`cyc_mark`) − 남은 값» 으로 되돌려 쌓는다 (`pace_sync`).  JIT_PACE ≥ 2 에서 음수가 되면 C 의 페이서로 나간다.
     *   ★낸 코드는 상위 32 비트로 부호를 본다 — 무장값은 언제나 0 ≤ 예산 < 2^31. */
    INT64    cyc_left;
    INT64    cyc_mark;
    /* ★§cpu-part — EFLAGS.ID 가 쓰기 가능하면 0x200000, 아니면 0 (CPUID 없는 486 · docs/device/DESIGN-486-CLASS.md §5).
     *   부품의 사실이라 `jit_load_cpu` 가 `cpuid_features()` 로 채운다.  DSL `idbit()` 이 읽는다 (POPF).  맨 뒤 — 오프셋 표. */
    UINT32   efl_id;
    /* ★§xmm-res (DESIGN-P4-CLASS C2 뒤 R1) — 게스트 XMM0-15 · MXCSR 이 지금 «호스트 레지스터에 얹혀 있나» (1) · 이미지가 정본인가 (0).
     *   SSE 진입 (`jit_simd_xmm_enter`) 이 세우고, C 로 들어가는 자리의 가드 (`je_xmm_guard` · `JIT_XMM_GUARD`) 가 내린다
     *   (`jit_xmm_spill_c`).  번역 코드가 [rbp + JIT_XMM_RES_DISP] 로 읽는다.  게스트 상태가 아니다 (C 에선 늘 0). */
    UINT32   xmm_res;
} jit_cpu_t;

/* 모드 워드의 비트.  bit0..2 는 옛 `dc_mode` 그대로 (디코더·방출기가 이 셋을 읽는다). */
#define JIT_MODE_IS32   1u   /* CS.D — 기본 오퍼랜드/주소 크기 */
#define JIT_MODE_PE     2u   /* CR0.PE */
#define JIT_MODE_VM     4u   /* EFLAGS.VM */
/* ★PG 는 축이 «아니다» (2026-09-17): PG=0 에서 mmu 가 TLB 를 identity 로 채우므로(§tlb-identity)
 *   접근 꼬리 바이트가 PG 에 안 갈린다 — 키에 넣으면 토글마다 재번역만 는다. */
#define JIT_MODE_AC     8u   /* CR0.AM ∧ EFLAGS.AC ∧ CPL3 — #AC 가 무장됐다 (§ac-axis: 정렬 검사 한 줄) */
/* ★§flat-axis (2026-09-18, 사용자: 「flat 이면 세그먼트 검사 생략 같은 컴파일 시간 분기가 안 접혀 있다」) —
 *   PE ∧ ¬VM ∧ ES·SS·DS 셋이 전부 flat(base 0 · limit 4G−1 · P·S·데이터·expand-up·W).  QEMU 의 HF_ADDSEG 와
 *   같은 자리: 이 비트가 선 블록은 그 세 세그먼트의 게이트(속성·자리올림·한계)와 `+ base` 를 **안 낸다** —
 *   키에 있으니 «검사 생략» 이 아니라 «검사 결과가 번역 시간 상수».  PE 에서 ES/DS/SS 적재는 블록을 끝내지 않는다 —
 *   적재 뒤 §flat-guard(jit.c)가 이 비트가 «실제로» 갈렸을 때만 이 명령까지 커밋하고 모드를 더럽혀 나간다
 *   (C 적재 = `load_seg_protected_ex` 는 더럽히기만 한다 — 다음 홉이 다시 센다).
 *   FS/GS/CS 는 게이트 그대로 (Win95 FS = TIB, flat 이 아니다). */
#define JIT_MODE_FLAT  16u
/* ★§tlb-tags — CPL3.  접근 꼬리가 user/supervisor 태그를 번역 시간에 고른다.  AC 비트가 이미 CPL 을 보던 자리라
 *   더럽히는 배관은 같다 (far 이동 `flow_done` · 폴트 전달은 체인을 끊는다). */
#define JIT_MODE_CPL3  32u
/* ★§z0-axis (2026-10-02) — FLAT 의 한계만 푼 판: PE ∧ ¬VM ∧ ES·SS·DS 셋 다 base 0 · P·S·데이터·expand-up·W ∧ SS.D,
 *   그리고 셋이 다 평탄하지는 «않다» (그러면 FLAT — 두 비트는 배타).  DJGPP(Quake) 의 모양이다.  이 비트가 선 블록은 그
 *   세 세그먼트의 게이트를 «하한 0 · base 0» 판(`off + w − 1 ≤ hi` 하나)으로 낸다 — 한계는 런타임 `segfb` 에서 읽으므로
 *   한계가 바뀌어도 블록은 그대로 맞다.  배관(키 · §flat-guard · C 적재의 더럽히기)은 FLAT 과 같다. */
#define JIT_MODE_Z0    64u
/* ★§zd-axis (2026-10-11) — FLAT·Z0 가 둘 다 선 조합 = «아래로 확장 평탄»: PE ∧ ¬VM ∧ ES·SS·DS 셋 다 base 0 · P·S·데이터·
 *   expand-DOWN·W · B=1 (상한 4G−1).  Win95 의 Win32 평탄 데이터 셀렉터가 이 모양이다 (0x13F: limit 0xD880 · attrib 0x4F7 —
 *   낮은 ~55 KB 를 폴트로 잡는다).  이 비트 조합이 선 블록은 세 세그먼트의 게이트를 «하한 하나» 판으로 내고 `+ base` 를 안 낸다 —
 *   하한은 런타임 `segfb` 에서 읽는다 · 4G 넘김은 FLAT 처럼 걸침·창 폴트가 거른다.  모드 워드 8 비트가 다 차서 배타였던 두 비트의
 *   남는 조합을 쓴다 — 그래서 FLAT·Z0 를 보는 자리는 «비트가 섰나» 가 아니라 `JIT_MODE_SEGCLS` 로 «정확히 그 부류인가» 를 본다. */
#define JIT_MODE_SEGCLS (JIT_MODE_FLAT | JIT_MODE_Z0)
#define JIT_MODE_ZD     (JIT_MODE_FLAT | JIT_MODE_Z0)
/* ★§eu-axis (2026-10-21) — 부류 필드 = FLAT · Z0 · AC 세 비트 (8 상태).  AC(#AC 무장)는 드물어서 (Win95 · Win3.1 · FMINES 번역 0 블록)
 *   Z0 · ZD 와 겹치던 두 조합을 «expand-up 부류» 에 넘긴다: EU32 = Z0|AC · EU16 = FLAT|Z0|AC.  AC 가 무장되면 Z0 · ZD · EU 는
 *   «일반 + AC» 로 떨어진다 (FLAT + AC 는 그대로).
 *   EU = PE ∧ ¬VM ∧ SS 가 expand-up 쓰기 데이터 ((속성 & 0x9E) == 0x92) ∧ ES · DS 가 «아래로 확장 데이터» 가 아님 ((속성 & 0x9C) ≠ 0x94 —
 *   널 · 읽기 전용 · 읽을 수 있는 코드 포함: 그 구간은 하한 0 이거나 빈 구간 [1, −1] 이라 상한 하나로 판정이 같다) ∧ FLAT · Z0 · ZD 아님.
 *   base · 한계는 아무거나.  SS.D 로 둘 (EU32 · EU16).  EU 블록의 ES · SS · DS 접근은 «상한 하나 + base» 인라인 게이트 · push/pop
 *   인라인 (§3.3g 의 V86 꼴) — 그 밖 (FS · GS · CS · 옛 경로) 은 일반 부류와 같다.  (16 비트 PM 코드는 DS · ES 가 널인 때가 많다 — 널을
 *   받지 않으면 적재마다 부류가 오락가락해 홉이 늘었다: 2026-10-21 TB35 DOS 프롬프트 (pm16) −6 %.)
 *   ★옛 비트 검사는 아래 매크로로만 — EU32 는 Z0 비트를 · EU16 은 FLAT · Z0 비트를 든다. */
#define JIT_MODE_CLSM   (JIT_MODE_FLAT | JIT_MODE_Z0 | JIT_MODE_AC)
#define JIT_MODE_EU32   (JIT_MODE_Z0 | JIT_MODE_AC)
#define JIT_MODE_EU16   (JIT_MODE_FLAT | JIT_MODE_Z0 | JIT_MODE_AC)
#define JIT_IS_FLAT(m)  (((m) & JIT_MODE_SEGCLS) == JIT_MODE_FLAT)
#define JIT_IS_Z0(m)    (((m) & JIT_MODE_CLSM) == JIT_MODE_Z0)
#define JIT_IS_ZD(m)    (((m) & JIT_MODE_CLSM) == JIT_MODE_ZD)
#define JIT_IS_EU32(m)  (((m) & JIT_MODE_CLSM) == JIT_MODE_EU32)
#define JIT_IS_EU16(m)  (((m) & JIT_MODE_CLSM) == JIT_MODE_EU16)
#define JIT_HAS_AC(m)   (((m) & (JIT_MODE_AC | JIT_MODE_Z0)) == JIT_MODE_AC)
#define JIT_IS_SS32B0(m) (JIT_IS_FLAT(m) || JIT_IS_Z0(m) || JIT_IS_ZD(m))   /* 옛 `m & (FLAT|Z0)` — ES·SS·DS base 0 · SS.D = 1 */
#define JIT_IS_FLATBIT(m) (JIT_IS_FLAT(m) || JIT_IS_ZD(m))                   /* 옛 `m & FLAT` */
static inline BOOLEAN jit_seg_is_z0_data(const vm_seg_t *sg)
{
    return sg->base == 0 && (sg->attrib & 0x9Eu) == 0x92u;
}
static inline BOOLEAN jit_seg_is_flat_data(const vm_seg_t *sg)
{
    return jit_seg_is_z0_data(sg) && sg->limit == 0xFFFFFFFFu;
}
static inline BOOLEAN jit_seg_is_eu_data(const vm_seg_t *sg) { return (sg->attrib & 0x9Eu) == 0x92u; }   /* §eu-axis — SS */
static inline BOOLEAN jit_seg_is_eu_ok(const vm_seg_t *sg) { return (sg->attrib & 0x9Cu) != 0x94u; }     /* §eu-axis — ES·DS: 하한이 0 이거나 빈 구간 (아래로 확장 데이터만 아니면) */
/* ★§zdw — ZD 창이 서면 (g_zdw_on) ZD 부류에 «한계 ≤ 64 KB − 1» 을 더한다: 게이트 없는 ZD 블록의 하한 검사를 ZD 창의 «비운 아래 16
 *   페이지» 가 대신한다 (그 페이지의 접근은 늘 폴트 → 처리기가 게이트 실패로 적어 정본 느린 길 `mem_get` 이 정확히 판정).  한계가
 *   그보다 크면 ZD 가 아니다 (일반 부류 — 게이트).  Win95 의 Win32 평탄 데이터 셀렉터 한계는 0xD880.  (첫 판은 2 MB 칸 통째였는데
 *   Win98 탐색기가 0x20000 · 0x61000 (DOS 영역 — 한계 위) 을 초당 수만 번 짚어 폴트가 됐다 — 그래서 페이지 단위.) */
#define JIT_ZDW_LIMMAX  0xFFFFu
#define JIT_ZDW_TRAP_PG ((JIT_ZDW_LIMMAX + 1u) >> 12)
extern UINT8 g_zdw_on;
static inline BOOLEAN jit_seg_is_zd_data(const vm_seg_t *sg)
{
    return sg->base == 0 && (sg->attrib & 0x9Eu) == 0x96u && (sg->attrib & VM_SEG_ATTR_DB)
        && (!g_zdw_on || sg->limit <= JIT_ZDW_LIMMAX);
}
/* ★§win0 — CR0.PG.  창(DESIGN-JIT-RING0 단계 0)은 PG=0 블록에만 단다 — PG 를 키에 넣어 PG=0·PG=1 블록이 따로 산다
 *   (PG 전환마다 캐시를 비우는 판은 DOS/4GW 의 실모드 왕복마다 비워 9~13 % 느렸다).  창 노브가 꺼져 있으면 안 세운다 —
 *   노브를 끈 판의 블록 키는 예전 그대로다. */
#define JIT_MODE_PG   128u
extern UINT8 g_win_on;
static inline UINT8 jit_mode_compute(const jit_cpu_t *c)
{
    UINT8 m = 0u;
    if ((c->cr0 & 1u) && !(c->rflags & (1ull << 17))
        && jit_seg_is_z0_data(&c->seg[VM_SEG_ES]) && jit_seg_is_z0_data(&c->seg[VM_SEG_SS])
        && jit_seg_is_z0_data(&c->seg[VM_SEG_DS])
        && vm_seg_is_32bit(c->seg[VM_SEG_SS])) {        /* ★SS.D 도 — 스택 폭이 번역 시간 상수 (32) */
        if (jit_seg_is_flat_data(&c->seg[VM_SEG_ES]) && jit_seg_is_flat_data(&c->seg[VM_SEG_SS])
            && jit_seg_is_flat_data(&c->seg[VM_SEG_DS]))  m |= JIT_MODE_FLAT;
        else                                              m |= JIT_MODE_Z0;   /* §z0-axis */
    } else if ((c->cr0 & 1u) && !(c->rflags & (1ull << 17))
               && jit_seg_is_zd_data(&c->seg[VM_SEG_ES]) && jit_seg_is_zd_data(&c->seg[VM_SEG_SS])
               && jit_seg_is_zd_data(&c->seg[VM_SEG_DS]))
        m |= JIT_MODE_ZD;                                                       /* §zd-axis (B=1 이라 SS.D 도 선다) */
    else if ((c->cr0 & 1u) && !(c->rflags & (1ull << 17))
             && jit_seg_is_eu_data(&c->seg[VM_SEG_SS]) && jit_seg_is_eu_ok(&c->seg[VM_SEG_DS]) && jit_seg_is_eu_ok(&c->seg[VM_SEG_ES]))
        m |= vm_seg_is_32bit(c->seg[VM_SEG_SS]) ? JIT_MODE_EU32 : JIT_MODE_EU16;  /* §eu-axis */
    if (c->cpl == 3u)                            m |= JIT_MODE_CPL3;
    if (vm_seg_is_32bit(c->seg[VM_SEG_CS]))      m |= JIT_MODE_IS32;
    if (c->cr0 & 1u)                             m |= JIT_MODE_PE;
    if (c->rflags & (1ull << 17))                m |= JIT_MODE_VM;   /* RFLAGS_VM (jit_internal.h 보다 앞이라 값으로) */
    if ((c->cr0 & (1ull << 18)) && (c->rflags & (1ull << 18)) && c->cpl == 3u) {
        if (m & JIT_MODE_Z0) m &= (UINT8)~JIT_MODE_SEGCLS;                       /* §eu-axis — Z0 · ZD · EU + AC → 일반 + AC */
        m |= JIT_MODE_AC;
    }
    if (g_win_on && (c->cr0 & (1ull << 31)))     m |= JIT_MODE_PG;   /* §win0 */
    return m;
}
extern UINT8 g_win_vm;
extern UINT64 g_win_gs[8], g_win_gs_cur;
/* §win-pg — PG(7)·CPL3(5) → 0·1 항등 · 4 감독자 · 5 사용자 (mmu.c) · ★§zdw — ZD ∧ CPL3 ∧ PG (모드 & 0xF8 == 0xF0) → 7 = ZD 창
 *   (ZD 창이 꺼진 판은 g_win_gs[7] = 사용자 창). */
#define JIT_MODE_ZDW_M  (JIT_MODE_CLSM | JIT_MODE_CPL3 | JIT_MODE_PG)
#define JIT_MODE_ZDW_V  (JIT_MODE_ZD | JIT_MODE_CPL3 | JIT_MODE_PG)
#define JIT_WIN_GS_IX(m) ((((UINT32)(m) & JIT_MODE_ZDW_M) == JIT_MODE_ZDW_V) ? 7u : (((UINT32)(m) >> 5) & 5u))
/* 게이트 없는 ZD 블록 (§zdw) — 이 모드의 ES·SS·DS 창 접근은 하한 게이트를 안 낸다 */
#define JIT_IS_ZDW(m)   (g_zdw_on && (((UINT32)(m) & JIT_MODE_ZDW_M) == JIT_MODE_ZDW_V))
extern volatile int g_r0_in;
/* ★§win-fs — the window's segment prefix and its base instruction.  Linux: GS.  Windows: FS — there the C code that runs
 *   inside the ring-0 runtime VM reads its TEB through GS (TLS · errno · stack probes), so GS base must stay the TEB and the
 *   window moves to FS (x64 Windows does not use FS in user mode).  One place for the byte; mem.jem gets it from jemgen
 *   --winseg (Makefile on Windows_NT).  DESIGN-WINDOWS-PORT §링 0 런타임 VM ②. */
#ifdef _WIN32
#define JIT_WSEG   0x64u
#define JIT_WRSEGBASE "wrfsbase %0"
#define JIT_WSEG_WRBASE_MODRM 0xD2u   /* wrfsbase r10 = F3 49 0F AE D2 */
#else
#define JIT_WSEG   0x65u
#define JIT_WRSEGBASE "wrgsbase %0"
#define JIT_WSEG_WRBASE_MODRM 0xDAu   /* wrgsbase r10 = F3 49 0F AE DA */
#endif
static inline void jit_mode_refresh(jit_cpu_t *c)
{
    c->jit_mode = jit_mode_compute(c); c->jit_mode_dirty = 0u;
    if (g_win_vm) {                                                  /* §ring0 B2 — GS base = 이 모드의 창 (밖이면 진입이 싣는다) */
        g_win_gs_cur = g_win_gs[JIT_WIN_GS_IX(c->jit_mode)];
        if (g_r0_in) __asm__ volatile(JIT_WRSEGBASE : : "r"(g_win_gs_cur) : "memory");
    }
}

/* ══ ★★§seg-bounds — 세그먼트 게이트를 «구간» 으로 (2026-09-26, 사용자 결정: 구간 미리 계산) ════════════════════
 *
 * 앞 구멍의 세그먼트 게이트(PE — V86 포함)가 접근마다 속성을 `and`/`cmp` 로 보던 것을 «구간 두 비교» 로 바꾸는 재료다:
 *   통과 ⇔ lo ≤ off ∧ off + (w − 1) ≤ hi   (64 비트 — 32 비트 자리올림이 저절로 «넘음» 이 된다)
 * 규칙은 정본 `seg_access_vec`(handlers.c) 한 줄씩:
 *   · P = 0(쓸 수 없음)                      → 빈 구간 (읽기·쓰기)
 *   · 쓰기는 «데이터 ∧ W» 만                  → 아니면 쓰기 빈 구간
 *   · expand-down 데이터                      → [limit + 1, upper],  upper = D ? 4G−1 : 0xFFFF
 *   · 그 밖(expand-up 데이터 · 코드)          → [0, limit]
 * 빈 구간 = [1, −1] (hi = 2⁶⁴−1 — 부호 있는 64 비트로 −1).  게이트는 차이의 «부호» 로 보므로 상한 하나만 보는 게이트
 *   (Z0 · §eu-axis) 도 늘 거절한다 (`hi − (off+w−1)` < 0).  ★부호 없는 비교를 쓰는 C (`jit_seg_bounds` 를 부르는 자리) 에는
 *   [1, 0] 으로 돌려준다 (그쪽에서 −1 은 «끝없는 상한» 이다).  ★정본 판정과 같은지 부팅 자기 검사(`jit_segfb_selftest`)가 무작위로 대조한다.
 * ★파생값이다 — 바뀌는 자리마다 다시 센다: 세그먼트 캐시(속성·한계)를 쓰는 C 자리가 전부 부른다 (번역 코드의 인라인 쓰기는
 *   리얼/V86 의 선택자·베이스뿐이라 구간과 무관하다).  빠진 자리는 C→JIT 진입의 대조가 잡아 로그를 남기고 고친다. */
static inline void jit_segfb_calc(const vm_seg_t *g, UINT64 out[4])
{
    UINT16  ar   = g->attrib;
    BOOLEAN data = (BOOLEAN)((ar & 0x18u) == 0x10u);
    UINT64  lo = 0u, hi = (UINT64)g->limit;
    if (!(ar & 0x80u)) { out[0] = out[2] = 1u; out[1] = out[3] = ~0ull; return; }
    if (data && (ar & 0x04u)) { lo = (UINT64)g->limit + 1u; hi = vm_seg_is_32bit(*g) ? 0xFFFFFFFFull : 0xFFFFull; }
    out[0] = lo; out[1] = hi;
    if (data && (ar & 0x02u)) { out[2] = lo; out[3] = hi; } else { out[2] = 1u; out[3] = ~0ull; }
}
/* ★§seg-real — 모드를 아는 판.  리얼(PE=0)은 캐시된 한계와 «방향» 만 본다: expand-down 데이터면 (limit, upper],
 *   그 밖은 [0, limit] — 읽기·쓰기 같다 (P · 타입 · W 는 안 본다).  PM 에서 expand-down SS 를 싣고 리얼로 돌아온 스택이
 *   실기에서 그 방향으로 산다 (tcpumemp — [0, limit] 로 보면 높은 SP 가 #SS 였다). */
static inline void jit_segfb_calc_m(const vm_seg_t *g, BOOLEAN pe, UINT64 out[4])
{
    if (pe) { jit_segfb_calc(g, out); return; }
    UINT16 ar = g->attrib;
    UINT64 lo = 0u, hi = (UINT64)g->limit;
    if ((ar & 0x18u) == 0x10u && (ar & 0x04u)) { lo = (UINT64)g->limit + 1u; hi = vm_seg_is_32bit(*g) ? 0xFFFFFFFFull : 0xFFFFull; }
    out[0] = out[2] = lo; out[1] = out[3] = hi;
}
static inline void jit_segfb_one(jit_cpu_t *c, int s)
{
    jit_segfb_calc_m(&c->seg[s], (BOOLEAN)(c->cr0 & 1u), c->segfb[s]);
    if (s == VM_SEG_SS) c->ss_ash = vm_seg_is_32bit(c->seg[VM_SEG_SS]) ? 0u : 16u;
}
static inline void jit_segfb_all(jit_cpu_t *c) { for (int s = 0; s < 6; s++) jit_segfb_one(c, s); }
/* ★§seg-real — 지금 모드에서 세그먼트 s 가 허용하는 오프셋 구간 [lo, hi] (읽기/쓰기) — `jit_segfb_calc_m` 과 같다.
 *   정본 `seg_access_vec` 과 같은 판정이다 (부팅 자기 검사가 두 모드 다 대조). */
static inline void jit_seg_bounds(const jit_cpu_t *c, int s, BOOLEAN wr, UINT64 *lo, UINT64 *hi)
{
    UINT64 fb[4];
    jit_segfb_calc_m(&c->seg[s], (BOOLEAN)(c->cr0 & 1u), fb);
    *lo = fb[wr ? 2 : 0]; *hi = fb[wr ? 3 : 1];
    if (*hi == ~0ull) *hi = 0u;                                   /* 빈 구간 → [1, 0] (부호 없는 비교 쪽) */
}
/* 캐시가 지금 세그먼트와 맞나 — 어긋난 세그먼트의 비트 집합 (0 = 맞다). */
static inline unsigned jit_segfb_stale(const jit_cpu_t *c)
{
    unsigned m = 0u;
    for (int s = 0; s < 6; s++) {
        UINT64 t[4]; jit_segfb_calc_m(&c->seg[s], (BOOLEAN)(c->cr0 & 1u), t);
        if (t[0] != c->segfb[s][0] || t[1] != c->segfb[s][1] || t[2] != c->segfb[s][2] || t[3] != c->segfb[s][3]) m |= 1u << s;
    }
    if (c->ss_ash != (vm_seg_is_32bit(c->seg[VM_SEG_SS]) ? 0u : 16u)) m |= 1u << VM_SEG_SS;
    return m;
}

/* ── ★★vcpu 로컬 스크래치 — 지역 값이 «호스트 레지스터 밖» 에 사는 자리 ─────
 *
 * DSL 본문의 지역 값(`let`/`var`)은 호스트 레지스터 R8~R11 에 앉는다
 * (`tools/dslc/calc.py` §VAR_REGS).  넷은 두 가지로 부족하다:
 *   · 개수 — `docs/cpu/dsl/LANGUAGE.md` §5.2 의 «값에 달린 주소» 스케치만 해도 셋이다
 *   · 수명 — SysV caller-saved 라 **겹 호출(C 헬퍼)을 건너 살 수 없다**
 *            (`docs/cpu/dsl/ARCHITECTURE.md` §4-a)
 *
 * ★그래서 저장 자리를 «블록마다» 가 아니라 «vcpu 마다» 둔다 (사용자 결정,
 *   2026-09-09).  블록 캐시는 65,536 개라 블록당 한 바이트가 64 KB 이지만
 *   (`jit_block.inc` §JIT_MAX_LOPS 의 그 계산) vcpu 는 하나라 넉넉해도 공짜다.
 *
 * ★★**새 비휘발성 레지스터를 태우지 않는다** — 이 영역은 `JR_BASE`(RBX)가 이미
 *   들고 있는 `jit_cpu_t *` 에서 «유도» 된다.  그래서:
 *     · 접근이 `[rbx + 상수]` 하나다.  오프셋이 빌드 상수라 **그냥 굽고
 *       재배치가 없다** (`JSYM_ADDR` 절대 주소와 갈리는 자리다)
 *     · RBX 는 콜리-세이브라 그 주소가 **겹 호출을 건넌다**
 *
 * ★칸을 `jit_cpu_t` «앞» 에 둔 이유가 둘이다:
 *   ① 변위가 음수 disp8 (-128…-8) 이라 접근이 4 바이트다.  뒤에 붙이면 오프셋이
 *      288+ 라 전부 disp32 = 7 바이트가 된다 (`je_modrm_d` 가 크기로 고른다).
 *   ② **`jit_cpu_t` 가 «순수 게스트 상태» 로 남는다.**  이 구조체는 통째로
 *      복사되는 자리가 여럿이다 (`jit_cpu_t cc = *c` — 페치 커서 · TF 경로 ·
 *      블록 A/B 되감기) — 스크래치가 그걸 따라다니면 안 된다.
 *
 * ★★불변량: **블록이 도는 `jit_cpu_t` 는 반드시 `jit_vcpu_t` 안에 박힌
 *   것이어야 한다.**  아니면 음수 변위가 남의 스택을 쓴다.  오늘 그 출처는
 *   `jit_run` 의 지역 하나뿐이고(→ `g_jit_active_c`), 블록 진입
 *   (`jit_fn`)과 손 핸들러가 받는 `c` 는 전부 그것이다.  `jit_run_block` 이
 *   그 동일성을 실제로 확인한다 — 깨지면 조용한 스택 파괴가 되므로. */
#include "jit_stubs.inc"   /* §call-stub — 겹 스텁 목록 (jit_vcpu_t.call_stub 의 크기) */
#define JIT_LET_N 16u
#define JIT_PSCR_N 24u   /* ★§proc 스필·지역 칸 — proc 마다 쓴 수를 생성물이 `_Static_assert` 로 묶는다 (넘치면 뒤 필드를 조용히 덮는다) */

/* ★§op-proc — 자리 레인 proc(`-> u64 opcall`)의 vcpu 표.  proc 마다 구간 하나 (축 × pe 벌 수 = `DSL_PROC_<이름>_N`, jit.c 가 대조한다). */
#define DSL_OPPROC_FAR_PM_BASE       0u      /* far_pm: 종류 3 × 폭 2 × pe 2 = 12 */
#define DSL_OPPROC_SEG_PM_BASE      12u      /* seg_pm: 세그먼트 6 × pe 2 = 12 (§desc-nocache) */
#define DSL_OPPROC_PUSHA_P_BASE     24u      /* pusha_p: 폭 2 × pe 2 = 4 (§stkproc — 스택 proc, 모드 워드마다 지연 굽기) */
#define DSL_OPPROC_POPA_P_BASE      28u      /* popa_p: 폭 2 × pe 2 = 4 (§stkproc) */
#define DSL_OPPROC_STOS_RUN_P_BASE  32u      /* stos_run_p: 폭 3 × 주소 2 × f 1 × pe 2 = 12 (§opproc — 지연 굽기) */
#define DSL_OPPROC_MOVS_RUN_P_BASE  44u      /* movs_run_p: 폭 3 × 주소 2 × f 1 × pe 2 × 세그 6 = 72 (§opproc — 세그 열쇠) */
#define DSL_OPPROC_LODS_RUN_P_BASE 116u      /* lods_run_p: 72 */
#define DSL_OPPROC_SCAS_RUN_P_BASE 188u      /* scas_run_p: 폭 3 × 주소 2 × f 1 × z 2 × pe 2 = 24 */
#define DSL_OPPROC_CMPS_RUN_P_BASE 212u      /* cmps_run_p: 24 × 세그 6 = 144 */
#define DSL_OPPROC_STOS_P_BASE     356u      /* stos_p: 12 (단일 원소) */
#define DSL_OPPROC_LODS_P_BASE     368u      /* lods_p: 72 */
#define DSL_OPPROC_SCAS_P_BASE     440u      /* scas_p: 12 */
#define DSL_OPPROC_MOVS_P_BASE     452u      /* movs_p: 72 */
#define DSL_OPPROC_CMPS_P_BASE     524u      /* cmps_p: 72 */
#define DSL_OPPROC_LES_P_BASE      596u      /* les_p: 폭 2 × dk 1 × pe 2 × 세그 6 = 24 (§opproc — 메모리 열쇠) */
#define DSL_OPPROC_LDS_P_BASE      620u      /* lds_p: 24 */
#define JIT_OPPROC_SPADD           644u      /* §spstub — SP += RSI (SS.D 접기) 스텁 · 손으로 굽는다 (노브와 무관한 한 벌) */
#define JIT_OPPROC_SPSET           645u      /* §spstub — SP  = RSI */
#define DSL_OPPROC_FLOW_INT_P_BASE 646u      /* flow_int_p: 폭 2 × f 1 × k 1 × pe 2 = 4 (§opproc — 값 인자: 즉치 · 다음 주소) */
#define DSL_OPPROC_FLOW_IRET_P_BASE 650u     /* flow_iret_p: 4 */
#define DSL_OPPROC_POP_SREG_B_P_BASE 654u    /* pop_sreg_b_p: 폭 2 × pe 2 × 세그 6 = 24 (§opproc — 세그 레지스터 열쇠) */
#define DSL_OPPROC_CALLF_RM_P_BASE 678u      /* callf_rm_p: 폭 1 × ik 1 × pe 2 = 2 (§opproc — 값 인자: 먼 포인터 · 복귀 IP) */
#define DSL_OPPROC_RETF_RM_P_BASE  680u      /* retf_rm_p: 2 */
#define DSL_OPPROC_RETFI_RM_P_BASE 682u      /* retfi_rm_p: 2 (값 인자: 조정 즉치) */
#define DSL_OPPROC_RETF_PM_P_BASE  684u      /* retf_pm_p: 폭 2 × k 1 × pe 2 = 4 (§opproc — proc 안 far_pm 호출) */
#define DSL_OPPROC_CALLF_PM_P_BASE 688u      /* callf_pm_p: 4 */
#define DSL_OPPROC_JMPF_RM_P_BASE  692u      /* jmpf_rm_p: 폭 1 × ik 1 × pe 2 = 2 (§opproc — 직접·간접 공용) */
#define DSL_OPPROC_JMPF_PM_P_BASE  694u      /* jmpf_pm_p: 4 (직접·간접 공용) */
#define DSL_OPPROC_UNARYM_P_BASE   698u      /* unarym_p: 폭 3 × f 4 × dk 1 × pe 2 × 세그 6 = 144 (§opproc — 메모리 RMW · 메모리 열쇠) */
#define DSL_OPPROC_ALU2M_P_BASE    842u      /* alu2m_p: 폭 3 × f 7 × dk 1 × sk 1 × pe 2 × 세그 6 = 252 (§opproc — 메모리 RMW · 즉치 = parg 1) */
#define DSL_OPPROC_ALU2MR_P_BASE   1094u     /* alu2mr_p: 폭 3 × f 7 × pe 2 × 레지스터 8 × 세그 6 = 2016 (§opproc — 메모리 RMW · 원천 레지스터 = 열쇠) */
#define DSL_OPPROC_PUSHF_P_BASE    3110u     /* pushf_p: 폭 2 × pe 2 = 4 (§bigproc — 몸은 proc · 블록엔 call 하나) */
#define DSL_OPPROC_POPF_P_BASE     3114u     /* popf_p: 4 */
#define DSL_OPPROC_CLI_P_BASE      3118u     /* cli_p: pe 2 */
#define DSL_OPPROC_STI_P_BASE      3120u     /* sti_p: pe 2 */
#define DSL_OPPROC_INS_RUN_P_BASE  3122u     /* ins_run_p: 폭 3 × 주소 2 × f 1 × pe 2 = 12 (§bigproc — REP INS) */
#define DSL_OPPROC_OUTS_RUN_P_BASE 3134u     /* outs_run_p: 12 × 세그 6 = 72 (§bigproc — REP OUTS · 원천 세그 열쇠) */
#define DSL_OPPROC_LFS_P_BASE      3206u     /* lfs_p: 폭 2 × dk 1 × pe 2 × 세그 6 = 24 (§bigproc — lds_p 와 같은 꼴) */
#define DSL_OPPROC_LGS_P_BASE      3230u     /* lgs_p: 24 */
#define DSL_OPPROC_LSS_P_BASE      3254u     /* lss_p: 24 */
#define DSL_OPPROC_BCD_AA_P_BASE   3278u     /* bcd_aa_p: f 2 × pe 2 = 4 (§bigproc — AAA/AAS) */
#define DSL_OPPROC_BCD_DA_P_BASE   3282u     /* bcd_da_p: 4 (DAA/DAS) */
#define DSL_OPPROC_BCD_AAD_P_BASE  3286u     /* bcd_aad_p: pe 2 (밑수 = 값 인자) */
#define DSL_OPPROC_BCD_AAM_P_BASE  3288u     /* bcd_aam_p: pe 2 */
#define DSL_OPPROC_DIV1V_P_BASE    3290u     /* div1v_p: 폭 2 × f 2 × pe 2 = 8 (§bigproc — DIV/IDIV r/m16·32 · 제수 = 값 인자) */
#define DSL_OPPROC_DIV1BV_P_BASE   3298u     /* div1bv_p: f 2 × pe 2 = 4 (DIV/IDIV r/m8) */
#define DSL_OPPROC_SYSDESC_SQV_P_BASE 3302u   /* sysdesc_sqv_p: 폭 2 × f 2 × pe 2 = 8 (§bigproc — LAR/LSL · 셀렉터·옛 값 = 값 인자) */
#define DSL_OPPROC_SEG_V86_BASE   3310u     /* seg_v86: 세그먼트 6 × pe 2 = 12 (§bigproc — 부팅 때 굽는다) */
#define DSL_OPPROC_IRET_RM_P_BASE 3322u     /* iret_rm_p: 폭 1 × pe 2 = 2 (리얼 · V86 16 비트 IRET — C 겹 없음) */
#define JIT_OPPROC_N                3324u
typedef struct {
    UINT64       lets[JIT_LET_N];   /* 128 B — 음수 disp8 범위에 «정확히» 맞다 */
    jit_cpu_t cpu;               /* ★JR_BASE 가 «여기» 를 가리킨다 */
    /* ★★느린 겹 호출을 «건너야» 하는 호스트 레지스터의 대피소 (R8–R11).
     *
     * DSL 의 지역 값은 R8–R11 에 산다 (`calc.py` §VAR_REGS) — 그런데 그 넷은
     * caller-saved 라 **겹 호출을 못 건넌다**.  메모리 접근은 평소엔 인라인이지만
     * TLB 미스·세그먼트 게이트·장치에서 **겹으로 bail** 하므로, 접근을 가로지르는
     * 지역 값은 거기서 조용히 깨진다.  ∴ 느린 블록이 앞뒤로 대피시킨다.
     * ★★**`cpu` «뒤» 다.**  앞(`lets`)은 음수 disp8 범위(-128…-8)를 정확히 채우고
     *   있어서, 거기 칸을 더하면 깊은 `lets` 가 disp32 로 밀리며 **방출 바이트가
     *   전부 움직인다**.  뒤에 두면 변위가 양수 disp32 이고 — 느린 경로에서만 쓰므로
     *   그 두어 바이트는 값이 없다.
     * ★`JR_BASE`(RBX)는 콜리-세이브라 이 주소가 호출을 건넌다. */
    UINT64       acc_save[4];       /* R8 · R9 · R10 · R11 */
    /* ★잔류 접근의 느린 길이 겹을 부르기 «앞» 에 RAX·RCX·RDX(게스트 EAX/ECX/EDX 의
     *   집)를 두는 자리.  파일에서 되읽으면 안 된다: 같은 명령이 겹 «앞» 에 그 집에 쓴 값이
     *   있을 수 있고(cmpxchg 의 `acc = dst` 뒤 MEM 쓰기), 그 값은 아직 파일에 없다.
     *   ∴ 집 그대로를 여기 내렸다가 되올린다 — 더티 여부를 안 묻는다. */
    UINT64       res_save[3];       /* RAX · RCX · RDX */
    /* ★잔류 문자열 쓰기(STOS/MOVS)의 «값이 EA 계산을 건너는» 자리.  잔류
     *   접근의 EA 머리가 RSI/RDI/R11 을 깨므로, 쓸 값을 여기 내려 두었다가 해결자가
     *   포인터를 세운 «뒤» 되읽어 `[rsi]` 에 넣는다 (명령당 문자열 쓰기 하나 — 고정 칸). */
    UINT64       str_wval;
    /* ── ★★«런» 의 스크래치 (D 단 ①, 2026-09-09) ────────────────────────
     *
     * `token t = elems(…)` 이 든 `str_tok_t` 가 겹 호출 셋(해결·벌크·커밋)을
     * **건너 살아야** 한다.  ∴ 호스트 레지스터가 아니라 여기 산다.
     * ★★`lets` 가 «아닌» 이유: 그 배열은 음수 disp8 창(-128…-8)을 정확히 채우고
     *   있어 남는 칸이 없다.  여기는 `cpu` 뒤라 disp32 이지만 번역 코드가 이 자리를
     *   짚는 것은 **호출당 `lea` 하나**뿐이라 폭이 문제가 안 된다.
     * ★크기는 `handlers.c` 가 `_Static_assert` 로 자기를 여기 묶는다 —
     *   `str_tok_t` 가 커지면 **빌드가 터진다** (조용히 남의 칸을 밟지 않는다). */
    UINT64       runtok[8];         /* str_tok_t × 2 — 토큰 둘 (MOVS) */
    /* ── ★★§res-slow-stub — 잔류 느린 길의 «공용 스텁» 표 (레버 4, 사용자 결정 2026-09-18) ──
     *
     * 접근 자리의 느린 팔(139~195 B)과 쓰기의 뒤 구멍(173~201 B)은 자리마다 바이트가 거의
     * 같았다 (R8~R10 대피 · flush-8 · 겹 호출 · bail · reload-8).  이제 그 몸은 아레나 밖
     * RWX 페이지에 «한 벌» 씩 있고(`jit.c` §res-slow-stub) 자리는 `movabs rsi,jea ; mov edi,k ;
     * call [rbp + JIT_SLOWSTUB_DISP(i)]` 21 B 다.  구멍 둘(그릇·k)이 인자 레지스터 둘(RSI·EDI —
     * 집이 아닌 스크래치라 자리에 저장/복구가 안 붙는다)이고, 나머지 축(종류·flags_live·add
     * 레지스터·폭·defer)은 «어느 칸을 부르나» 다.
     * ★자리가 `[rbp+disp32]` 간접 호출인 이유: 블록은 위치 무관(아레나 청크가 서로 다른 mmap
     *   이라 `call rel32` 는 재배치가 필요하다).  이 표는 `jit_vcpu_bind_stubs` 가 `jit_run`
     *   진입마다 채운다 — 스텁 페이지는 프로세스 상수다. */
    void        *slow_stub[16];     /* x87 포인터(레시피 9) 느린 팔 16 벌 (wflags 8 × homes 2) — ⑤(2026-09-21) 뒤 잔류 접근 스텁은 §proc 셸이 대신한다 */
    /* ★§call-stub — 번역 코드 안 겹의 공용 스텁 표 (`jit_stubs.inc` 목록 × homes).  자리 = `call [rbp+JIT_CALLSTUB_DISP(i)]`. */
    void        *call_stub[JIT_CALLSTUB_N];
    /* ★§rd-stub — B 판 닫힌 읽기의 느린 착지 스텁 (일반 4 · 장치 우선 24).  자리 = `call [rbp+JIT_RDSTUB_DISP(i)]`. */
    void        *rd_stub[28];
    /* ★§w-stub — B 판 쓰기의 중간 착지 (장치 순수 저장 6 · 일반 4 · 장치 RMW 24) · 뒤 커밋 (폭 5 × 셸 4 × 직행 2). */
    void        *wf_stub[34];
    void        *wb_stub[40];
    /* ★«지금 도는 블록» (DESIGN-CHAIN §4-d).  C 홉이 블록을
     *   부르기 전에 적고 돌아오면 지운다; 드라이버는 홉마다 `mov [rbp+JIT_CUR_DISP], b` 로 적고,
     *   직접 엣지의 `fn_chain` 이 엣지로 들어온 블록을 publish 한다.  소비자 = SMC 자기수정 가드(`selfmod_note`)
     *   · SIGFPE/SIGILL 핸들러 — 전부 `jit_cur_block()` 으로 읽는다. */
    const struct jit_block_s *cur;
    /* ★드라이버의 홉 계수: 체인 안에서 «완주한» 블록 수와 그 명령 수 (C 가 돌아와 합산한다 — 실행
     *   의미 있는 소비자는 없고 전부 통계·디버그 눈금, DESIGN-CHAIN §4).  드라이버를 부르기 전에 C 가 0 으로. */
    UINT32 exit_raw;                /* 드라이버: 마지막 블록의 이탈값 (조회가 스크래치를 다 쓰므로 여기 둔다) */
    /* ── ★§proc (docs/cpu/dsl/DESIGN-PROC.md §2) — DSL 겹의 칸 ──
     *   psave[11] : [0..2] = 부르는 쪽 var R8~R10 (셸 · direct 가 대피) · [3+n] = 집 n (proc 이 빌린 집 · C 호출 괄호) ·
     *   pscr[] : proc 의 스필·잎 인자 칸
     *   (`lets` 와 다른 구간 — 부르는 쪽의 let 이 살아 있다) · pk : 셸이 적는 k (bail 의 이탈값) ·
     *   proc_shell[4] : 자리가 `call [rbp+disp]` 로 부르는 셸 — 첨자 = flags_live | novar<<1 (`JIT_SHELL_IX`).
     *   novar 셸은 부르는 쪽 var(R8~R10)를 대피하지 않는다 (§novar — 그 자리 뒤에 안 읽힌다). */
    UINT64       psave[11];
    UINT64       pscr[JIT_PSCR_N];
    /* ★§res-dup ④ — «앞 proc → 뒤 proc» 인계 칸 (DSL 의 `KEEP<w>[i]`).  앞 proc 이 판정한 목적지(lin · TLB 항목)를
     *   남기고, 본문 B 가 돈 뒤 뒤 proc 이 검사 없이 커밋한다.  둘 사이에 아무것도 못 끼어드니 «두 번째 풀이» 가 없다.
     *   pscr 와 다른 구간이다 — 스필이 여기를 덮으면 안 된다. */
    UINT64       pkeep[4];
    UINT32       pk;
    UINT32       pk_pad_;
    void        *proc_shell[4];
    /* ★§op-proc (DESIGN-PROC §16) — 자리 레인 proc 의 주소 표와 그 셸.  블록은 위치 무관이라 `[rbp+disp]` 간접이다
     *   (proc_shell 과 같은 이유).  첨자 = `DSL_OPPROC_<이름>_BASE + DSL_PROC_<이름>_IDX(…)`. */
    void        *op_proc[JIT_OPPROC_N];
    void        *op_shell;
    void        *seg_proc[12];   /* ★§desc-nocache — 세그먼트 번호 → [0..5] PM 판 `seg_pm` · [6..11] `seg_v86` (구멍 번호로 `[rbp + idx*8 + d]` 로 짚는다) */
    UINT64       parg[3];        /* ★§op-proc — proc 의 둘째~넷째 인자 (첫째는 RSI).  부르는 쪽이 적고 proc 머리가 스필 칸으로 옮긴다 */
    /* ★§stub2 (DESIGN-STUB2 §3.3a) — 느린 짝의 칸.  창 스텁 폴트 때 VM #PF 처리기가 tgt·tgt2·pk2 를 적고 RIP 를 짝으로 돌린다.
     *   ret = 짝이 옮겨 둔 자리의 반환 주소 · lin/rmwp/rmwj/rmwv = RMW 앞 짝 → 뒤 짝 인계 (뒤 스텁도 같은 이유로 폴트한다). */
    void        *stub_tgt, *stub_tgt2, *stub_jmp;
    UINT32       stub_pk1, stub_pk1_pad_;
    UINT64       stub_ret, stub_lin, stub_rmwp;
    UINT32       stub_pk2;
    UINT8        stub_rmwj, stub_rmwv, stub_pad_[2];
    UINT64       pres;      /* §opproc — proc 판의 «결과» (레지스터 자리에 쓸 값 — 셸이 받아 쓴다) */
    UINT64       exit_rsp;  /* §exit-rsp — 블록 진입 RSP (드라이버·트램펄린이 적는다) · 공용 기계의 bail 이 여기서 RSP 를 되돌린다 */
    UINT64       bail_ret;  /* §prc-k — 공용 출구가 RSP 를 되돌리기 «전» 에 [exit_rsp−8] (블록이 부른 바깥 proc 자리의 반환 주소)을 적는다 */
    /* ★§ibridge — 명령 경계 브릿지 스텁 (DESIGN-JIT-EMIT-C §9) — 칸 = 노브 조합 (예산 1 · EIP 2 · 케이스 4).
     *   자리 = `call [rbp + JIT_IBRIDGE_DISP + 8·조합]`.  칸 0 은 안 쓴다 (노브가 다 꺼진 판은 자리가 없다). */
    void        *ibridge[8];
    void        *xmm_spill;   /* ★§xmm-res — 내리기 스텁 (호출자 저장 레지스터 · 플래그 보존) · 가드가 `call [rbp + JIT_XMM_SPILL_DISP]` */
    void        *xmm_load;    /* ★§sse-mem — 싣기 스텁 (같은 보존 · jit_simd_xmm_enter) · 빠른 SSE 메모리 꼴이 주소 뒤 `call [rbp + JIT_XMM_LOAD_DISP]` */
    /* ★§fam-count — JIT_STATS=fam 의 실행 계수 (케이스 × 모드).  명령 경계 브릿지(`jit_emit_fam_bridge`)가
     *   `lea +1` 로 올린다.  ★`cpu` 안이 아니라 «뒤» 다: 번역 경로가 `jit_cpu_t cc = *c` 로 cpu 를 통째 복사하므로
     *   6 KB 가 거기 있으면 계측을 꺼도 블록 번역마다 복사된다.  게스트 상태가 아니다(스냅샷 밖). */
    UINT64       fam_count[JFAM_SLOTS];
} jit_vcpu_t;
#define JIT_STUB_DISP(f) ((int)__builtin_offsetof(jit_vcpu_t, f) - (int)__builtin_offsetof(jit_vcpu_t, cpu))   /* §stub2 칸 */
#define JIT_FAM_OFF ((int)__builtin_offsetof(jit_vcpu_t, fam_count) - (int)__builtin_offsetof(jit_vcpu_t, cpu))
#define JIT_XMM_RES_DISP   ((int)__builtin_offsetof(jit_cpu_t, xmm_res))
#define JIT_XMM_SPILL_DISP ((int)__builtin_offsetof(jit_vcpu_t, xmm_spill) - (int)__builtin_offsetof(jit_vcpu_t, cpu))
#define JIT_XMM_LOAD_DISP  ((int)__builtin_offsetof(jit_vcpu_t, xmm_load) - (int)__builtin_offsetof(jit_vcpu_t, cpu))
#define JIT_IBRIDGE_DISP ((int)__builtin_offsetof(jit_vcpu_t, ibridge) - (int)__builtin_offsetof(jit_vcpu_t, cpu))
#define JIT_PKEEP_DISP(i) ((int)__builtin_offsetof(jit_vcpu_t, pkeep) - (int)__builtin_offsetof(jit_vcpu_t, cpu) + (int)(i) * 8)
#define JIT_PSAVE_DISP(i) ((int)__builtin_offsetof(jit_vcpu_t, psave) - (int)__builtin_offsetof(jit_vcpu_t, cpu) + (int)(i) * 8)
#define JIT_PSCR_DISP(i)  ((int)__builtin_offsetof(jit_vcpu_t, pscr)  - (int)__builtin_offsetof(jit_vcpu_t, cpu) + (int)(i) * 8)
#define JIT_PK_DISP       ((int)__builtin_offsetof(jit_vcpu_t, pk)    - (int)__builtin_offsetof(jit_vcpu_t, cpu))
#define JIT_PRES_DISP     ((int)__builtin_offsetof(jit_vcpu_t, pres) - (int)__builtin_offsetof(jit_vcpu_t, cpu))
#define JIT_EXIT_RSP_DISP ((int)__builtin_offsetof(jit_vcpu_t, exit_rsp) - (int)__builtin_offsetof(jit_vcpu_t, cpu))
#define JIT_SHELL_IX(fl, memf) (((fl) ? 1u : 0u) | (((memf) & JIT_MEMF_NOVAR) ? 2u : 0u))
#define JIT_PROCSHELL_DISP(i) ((int)__builtin_offsetof(jit_vcpu_t, proc_shell) - (int)__builtin_offsetof(jit_vcpu_t, cpu) + (int)(i) * (int)sizeof(void *))
#define JIT_OPPROC_DISP(i)    ((int)__builtin_offsetof(jit_vcpu_t, op_proc) - (int)__builtin_offsetof(jit_vcpu_t, cpu) + (int)(i) * (int)sizeof(void *))
#define JIT_OPSHELL_DISP      ((int)__builtin_offsetof(jit_vcpu_t, op_shell) - (int)__builtin_offsetof(jit_vcpu_t, cpu))
#define JIT_SEGPROC_DISP      ((int)__builtin_offsetof(jit_vcpu_t, seg_proc) - (int)__builtin_offsetof(jit_vcpu_t, cpu))
#define JIT_PARG_DISP(i)      ((int)__builtin_offsetof(jit_vcpu_t, parg) - (int)__builtin_offsetof(jit_vcpu_t, cpu) + (int)(i) * 8)
/* ★§17 — 장치 proc 의 칸은 vcpu 가 아니라 자기 스택 틀이다 (`[rsp + 8i]`) — vcpu 를 모르는 루틴이라 C 에서도 부른다. */
#define JIT_DSCR_DISP(i)      ((int)(i) * 8)
/* `cur` 를 짚는 JR_BASE 상대 변위 — 같은 방식으로 «유도» 한다. */
#define JIT_CUR_DISP        ((int)__builtin_offsetof(jit_vcpu_t, cur)  \
                             - (int)__builtin_offsetof(jit_vcpu_t, cpu))
#define JIT_EXITRAW_DISP    ((int)__builtin_offsetof(jit_vcpu_t, exit_raw)  \
                             - (int)__builtin_offsetof(jit_vcpu_t, cpu))
/* 블록이 도는 `c` 에서 그 그릇으로 — 불변량(위)이 보장한다. */
static inline jit_vcpu_t *jit_vcpu_of(jit_cpu_t *c)
{ return (jit_vcpu_t *)(void *)((UINT8 *)c - __builtin_offsetof(jit_vcpu_t, cpu)); }
#define JIT_SLOWSTUB_N     16u
#define JIT_SLOWSTUB_X87   0u       /* x87/SIMD 포인터(레시피 9) 느린 팔 16 벌 (wflags 8 × homes 2) — §x87-slow-stub */
/* `slow_stub[i]` 를 짚는 JR_BASE 상대 변위 — 같은 방식으로 «유도» 한다. */
#define JIT_SLOWSTUB_DISP(i) ((int)__builtin_offsetof(jit_vcpu_t, slow_stub)  \
                              - (int)__builtin_offsetof(jit_vcpu_t, cpu)      \
                              + (int)(i) * (int)sizeof(void *))
#define JIT_WFSTUB_DISP(i)   ((int)__builtin_offsetof(jit_vcpu_t, wf_stub) - (int)__builtin_offsetof(jit_vcpu_t, cpu) + (int)(i) * (int)sizeof(void *))
#define JIT_WBSTUB_DISP(i)   ((int)__builtin_offsetof(jit_vcpu_t, wb_stub) - (int)__builtin_offsetof(jit_vcpu_t, cpu) + (int)(i) * (int)sizeof(void *))
#define JIT_RDSTUB_DISP(i)   ((int)__builtin_offsetof(jit_vcpu_t, rd_stub)  \
                              - (int)__builtin_offsetof(jit_vcpu_t, cpu)      \
                              + (int)(i) * (int)sizeof(void *))
/* `call_stub[i]` 를 짚는 JR_BASE 상대 변위 — 같은 방식으로 «유도» 한다. */
#define JIT_CALLSTUB_DISP(i) ((int)__builtin_offsetof(jit_vcpu_t, call_stub)  \
                              - (int)__builtin_offsetof(jit_vcpu_t, cpu)      \
                              + (int)(i) * (int)sizeof(void *))
/* 스텁 표를 채운다 — `jit_ensure()` 뒤, 블록이 돌기 전에.  `jit_run_block` 이 채워졌는지 단언한다. */
void jit_vcpu_bind_stubs(jit_vcpu_t *vc);

/* `lets[i]` 를 짚는 JR_BASE 상대 변위.  ★배치를 다시 적지 않는다 — 구조체에서
 * 유도하므로 사이에 칸이 끼면 값이 «따라 바뀐다» (같은 사실의 둘째 사본 금지). */
#define JIT_LET_DISP(i) ((int)__builtin_offsetof(jit_vcpu_t, lets)  \
                         - (int)__builtin_offsetof(jit_vcpu_t, cpu) \
                         + (int)(i) * (int)sizeof(UINT64))
/* `acc_save[i]` 를 짚는 JR_BASE 상대 변위 — 위와 같은 방식으로 «유도» 한다. */
#define JIT_ACCSAVE_DISP(i) ((int)__builtin_offsetof(jit_vcpu_t, acc_save)  \
                             - (int)__builtin_offsetof(jit_vcpu_t, cpu)    \
                             + (int)(i) * (int)sizeof(UINT64))
/* `res_save[i]` 를 짚는 JR_BASE 상대 변위 — 같은 방식으로 «유도» 한다. */
#define JIT_RESSAVE_DISP(i) ((int)__builtin_offsetof(jit_vcpu_t, res_save)  \
                             - (int)__builtin_offsetof(jit_vcpu_t, cpu)     \
                             + (int)(i) * (int)sizeof(UINT64))
/* `str_wval` 을 짚는 JR_BASE 상대 변위 — 같은 방식으로 «유도» 한다. */
#define JIT_STRWVAL_DISP    ((int)__builtin_offsetof(jit_vcpu_t, str_wval)  \
                             - (int)__builtin_offsetof(jit_vcpu_t, cpu))
/* «런» 의 토큰 `i` (0·1) — 같은 방식으로 «유도» 한다. */
#define JIT_RUNTOK_DISP(i) ((int)__builtin_offsetof(jit_vcpu_t, runtok)  \
                            - (int)__builtin_offsetof(jit_vcpu_t, cpu)  \
                            + (int)(i) * 4 * (int)sizeof(UINT64))

vm_exec_mode_t jit_mode(void);

/* Build the JIT's vm_ops from the HW backend (§2.7 (B)): inherits all
 * non-register ops + backend_id, overrides the register accessors to reach the
 * live jit_cpu_t.  Call once with the HW ops before the first backend swap.
 * (Phase B: defined; the swap into v->ops is Phase C.) */
void jit_ops_init(const vm_ops_t *hw);

/* Manual trigger.  The automatic VMEXIT-rate trigger (§2.2) is not wired
 * yet — vcpu_run consumes a pending request before each VM entry. */
void    jit_request_enter(void);
BOOLEAN jit_consume_enter_request(void);

/* Universal "break the jit flow" request (VM_EXIT analog).  Any code can ask
 * jit_run to return to vcpu_run at the next instruction/chain boundary — e.g.
 * an jit→KVM mode switch, a reset latch, or a UI action.  reason is one of the
 * JIT_EXIT_* codes (0 → a generic JIT_EXIT_REQUESTED).  Async-safe: it just
 * stamps a reason and rings the g_jit_exit doorbell the hot loop polls. */
void    jit_request_exit(int reason);

/* Sustained JIT mode: vcpu_run prefers jit_run every iteration,
 * dropping to one VM step per fallback (which also delivers guest IRQs).
 * The hot loop runs on the JIT → IOIO/MMIO storm eliminated.  Manual toggle
 * (automatic §2.2 trigger is a later increment). */
void    jit_set_sustained(BOOLEAN on);
BOOLEAN jit_in_sustained(void);
/* TRUE while the JIT is the live executor (register file swapped in).
 * Backend-neutral device code (smm_enter) consults this to tell whether the op
 * it dispatches runs under jit or the HW VM — see smm.c's SMI gate. */
BOOLEAN jit_is_executing(void);
/* TEST mode: pure JIT, no VM step; coverage gaps report "[test-gap]" and
 * halt via checkpoint_break (no HV switching).  Armed at runtime only —
 * chk-cmd jit-testmode / KVM_TESTCPU_* env knobs (the TESTCPU oracle path). */
void    jit_set_test_mode(BOOLEAN on);
BOOLEAN jit_in_test_mode(void);

/* §no-undef — 미정의·구현 정의 비트를 HV(실리콘)와 비트 단위로 같게 낸다 (run.c).  실행 노브
 * `JIT_NO_UNDEFINED` 를 안 주면 검증(markverify · test-mode)이 무장된 동안 켜지고, `=1` 은 언제나 · `=0` 은 검증 중에도
 * 끈다 (평소 판을 캠페인으로 태울 때).  proc 방출 함수는 이 값을
 * 읽어 그 축의 판을 고른다. */
extern BOOLEAN g_jit_no_undef;
BOOLEAN jit_no_undefined(void);
void    jit_no_undef_refresh(void);   /* 무장 상태가 바뀌면 부른다 — 값이 바뀌면 번역을 버린다 */
/* §null-clr (12-12) — DS/ES/FS/GS 에 null 셀렉터를 «적재» 할 때 (mov/pop = load_seg_protected_ex · DSL seg_pm ·
 *   V86 인터럽트 진입) 숨은 base·limit 은 실리콘마다 다르다: AMD NullSelectorClearsBase (CPUID 8000_0021 EAX[6] · Zen 4)
 *   호스트의 HV 축은 0, Zen 1 은 옛 값 유지 (tcpupm32 · tcpuv86p sweep 실측).
 *   ★IRET 바깥 복귀의 «무효화» (DPL < CPL 인 세그먼트를 null 로) 는 Zen 4 HV 축도 옛 base·limit 을 남긴다 (같은 sweep —
 *   거기 걸었더니 그 세그먼트들이 거꾸로 갈렸다) — 그래서 handlers.c 의 IRET 자리에는 안 건다.  RETF 바깥 복귀도 같은 규칙으로
 *   두었다 (tcpuretf 는 양쪽 다 통과 — 그 무효화를 안 밟는 듯 · RETF 만 따로 잰 적 없음).
 *   게스트는 32 비트에서 못 본다 (null 세그먼트로 접근하면 #GP).  평소엔 옛 값 유지 · §no-undef 가 켜졌고 호스트가 그 비트를
 *   가졌을 때만 HV 축처럼 지운다.  값 = g_jit_no_undef && 호스트 비트 (jit_no_undef_refresh 가 세운다). */
extern BOOLEAN g_jit_null_clears;
static inline void jit_null_hidden(jit_cpu_t *c, int s)
{ if (g_jit_null_clears) { c->seg[s].base = 0; c->seg[s].limit = 0; } }

/* Truncation profiler (config.h JIT_MEAS).  Arm the phase-cost sweep: the next
 * jit_run loop-top runs it once on the parked instruction, then disarms.
 * Defined only under JIT_MEAS — reference it from guarded call sites. */
void    jit_meas_arm(UINT64 iters);
/* Toggle the stream profiler: per-phase averages over the real instruction
 * stream, printed ~1×/s, with the realistic dcache-entry footprint penalty
 * (lookup1 cold-residency − lookup2 warm-floor).  JIT_MEAS only. */
void    jit_meas_stream_set(BOOLEAN on);

/* Decode-cache coherence: vcpu_run calls this after each VM step so the next
 * jit_run flushes the decode cache (a native excursion may have modified code
 * pages without going through the JIT's stamp-tracked writes). */
void    jit_note_vm_step(void);

/* Live-jit-window coherence for serialization (no-ops when no window is
 * active).  sync_in refreshes the JIT's register file from the loaded
 * VMCB + v->gprs after a snapshot restore (and flushes the decode cache —
 * RAM was rewritten); the snapshot engine calls it after its RAM stream and
 * BEFORE its accessor-routed GPR restore (ordering is load-bearing).
 * sync_out (c → VMCB + v->gprs migration) is no longer needed on the save
 * path — iops_save_hw_state marshals the blob directly from the register
 * file — and remains only as the VMX fallback inside that wrapper.
 * History: without window coherence a UI/ISR-context save tore CPU-vs-RAM
 * (Tyrian exit-modal snapshot → resume #GP / RTE 216). */
void    jit_snapshot_sync_out(vcpu_t *v);
void    jit_snapshot_sync_in(vcpu_t *v);

/* Toggle the per-fallback [jit-gap] serial log (default on — the coverage
 * gap-finder).  Turn off for a fair perf measurement: the per-fallback serial
 * write is by far the dominant jit overhead. */
void    jit_set_gap_log(BOOLEAN on);

/* Gap-skip (new-harness bring-up): in test/markverify mode, SKIP an uncovered op
 * (advance RIP past it, don't execute) and continue instead of FREEZE-ing on it.
 * The form-under-test then diverges (a genuine FAIL, not a false-pass) and the
 * whole suite completes, surfacing every gap in one pass.  Off by default; only
 * safe for single-op-under-test catalogs that re-seed each form. */
void    jit_set_gap_skip(BOOLEAN on);

/* Bisection harness: auto-switch sustained-JIT → full hypervisor after N
 * interpreted instructions.  Set at the pre-run break, then binary-search N to
 * localize the corrupting instruction the resync oracle can't catch.  0=off. */
void    jit_set_budget(UINT64 n);

/* Total jit-instruction count (for correlating async events like IRQ
 * injection against the bisection-localized corruption window). */
UINT64  jit_gcount(void);
/* JIT 레그의 C 진입 수 — strand 트립와이어의 진행 척도 (vcpu.c). */
UINT64  jit_c_entries(void);

/* §rate-hlt — HLT 실행 횟수.  instr/s 와 «반드시 같이» 읽는다(run.c 주석). */
void    jit_note_hlt(void);
UINT64  jit_hlt_count(void);
UINT64  jit_hlt_wall(void);


/* TEMP fallback-category mask (bisect which jit handler must defer to VM).
 * bit0=IRET bit1=INTn bit2=far-transfer bit3=segload.  chk-cmd jit-fbmask. */
void    jit_set_fb_mask(UINT32 m);

/* IRQ/exception causal-ring hook: vcpu.c calls this on every intercepted
 * exception (VM_EXIT_EXCEPTION) so the ring interleaves the VM's exception
 * stream with the JIT's delivery/IRET/LGDT-LIDT events.  Fires a
 * one-shot ring+state dump on the delivery-failure signature (#GP with the
 * IDT bit set in the error code) — see jit.c irqdbg. */
void jit_irqdbg_exc(vcpu_t *v, UINT8 vec, UINT32 err);

/* Basic-block JIT — the sole software executor (no compile-time
 * gate).  Reports whether the native-block path is live: it is, unless the JIT
 * cache failed to allocate (degenerate → the guest is handed to the VM).  The old
 * inline JIT-vs-jit self-check is retired — correctness is now anchored by the
 * markverify/sweep HV oracle running on the JIT path. */
BOOLEAN jit_is_on(void);

/* ★jit_run 의 종료 사유 — JIT 엔진이 «왜 창을 끝냈나» 를 vcpu 에 알리는 사실이다.  다음 엔진·CPU 모델을 정하는 것은
 * vcpu 다 (vcpu_run): 예산 도달이면 HV_ONLY 로, 틈이면 1 명령 VM 스텝, test 모드면 정지.  0 = 계속 (루프 안에서만). */
typedef enum {
    JIT_EXIT_NONE                 = 0,
    JIT_EXIT_WINDOW_CAP           = 1,   /* n>=MAX, outside perm-HV/sustained/test — silent */
    JIT_EXIT_FALLBACK             = 2,   /* coverage gap; already logged [jit-gap] — silent */
    JIT_EXIT_FETCH_PF_DELIVERFAIL = 3,
    JIT_EXIT_FETCH_CS_LIMIT       = 4,   /* EIP > CS.limit, but we cannot deliver the #GP(0) in-jit → VM raises it */
    /* (5 = 옛 JIT_EXIT_HLT_CPL — CPL>0 HLT 의 #GP 는 번역 코드의 `cpl0_ok` 가 앞에서 세운다, ③) */
    JIT_EXIT_HLT_IF0              = 6,
    JIT_EXIT_HLT_UI_PAUSE         = 7,
    JIT_EXIT_HLT_RESET            = 8,
    JIT_EXIT_HLT_SPINCAP          = 9,
    JIT_EXIT_BUDGET               = 10,  /* JIT_BUDGET 도달 (bisect 착지) — 루프는 TRAP 으로 끊고 꼬리가 이 사유로 바꾼다 */
    JIT_EXIT_DB_DELIVERFAIL       = 11,
    JIT_EXIT_UI_PAUSE             = 12,
    JIT_EXIT_TRAP                 = 13,  /* TRAP= gcount 스케줄러(icount)·ip 브릿지 — DESIGN-TRAP §5 */
    JIT_EXIT_IRQ_DELIVERFAIL      = 14,
    JIT_EXIT_REQUESTED            = 15,  /* jit_request_exit(): external/mode-switch (e.g. jit→KVM) asked the loop to return */
    JIT_EXIT_EVENTINJ             = 16,  /* 창 머리에 걸린 사건(EVENTINJ)을 JIT 이 배달 못 한다 → VM 스텝이 주입 */
    JIT_EXIT_MARKER               = 17,  /* markverify 영역 마커(E6 E9 · 8A00 VERIFY_*)를 지났다 — 판단은 vcpu 쪽 markverify */
} jit_exit_t;

/* 틈이 «아닌» 사유 (외부 요청·트랩·예산·UI·리셋) — 그 뒤의 VM 리프 한 명령은 브릿지 밖이라 gcount 에 안 잡힌다
 * (JIT_RECORD/REPLAY 가 리프를 건너뛰는 조건). */
static inline BOOLEAN jit_exit_nogap(jit_exit_t r)
{
    return r == JIT_EXIT_REQUESTED || r == JIT_EXIT_TRAP || r == JIT_EXIT_BUDGET || r == JIT_EXIT_MARKER ||
           r == JIT_EXIT_UI_PAUSE  || r == JIT_EXIT_HLT_UI_PAUSE || r == JIT_EXIT_HLT_RESET;
}

/* One software-JIT window: load cached state, execute implemented
 * instructions until one falls back to VM (or the safety cap), write the
 * cached state back.  Returns why the window ended.  Safe to
 * call from any host context where the guest is not currently running
 * (VMCS/VMCB live) — i.e. between VM entries or at a checkpoint break. */
jit_exit_t jit_run(vcpu_t *v);

/* Marker-bounded sweep region notification — called from the guest debug port
 * when the COM writes VERIFY_START (is_start=TRUE) / VERIFY_END (FALSE) around the
 * instruction-under-test codebuf call.  The differential consumes these to snapshot
 * full state at START and compare jit-vs-HV over the whole region at END (once
 * per case, full regs+memory).  Inert when the marker sweep is off. */
void jit_verify_marker(BOOLEAN is_start);

/* The form's undefined-flag mask, written by the lite COM just before VERIFY_START
 * so the marker-bounded differential masks architecturally-undefined RFLAGS bits
 * (which jit and native may legitimately differ on). */
void jit_verify_set_undef(UINT16 undef);

/* Marker-bounded verify mode: guest runs under pure jit; the VERIFY_START/END
 * markers trigger a once-per-case full-state jit-vs-HV region comparison. */
void  jit_set_markverify(UINT8 on);
UINT8 jit_in_markverify(void);

/* Host IOIO 0xE9 hook for the HV replay leg of the sweep differential: while
 * a replay leg is running, any guest OUT 0xE9 is that region's END marker.  Returns
 * TRUE (and latches the END) if consumed; FALSE outside a replay (→ e9 log). */
BOOLEAN jit_mv_hv_marker_hit(void);
/* Freeze/dump helper: sync the live jit register file to the canonical
 * backend state so a snapshot taken mid-jit (incl. off-BSP) reflects the
 * jit's real position, not the stale last-VM regs.  No-op if no jit
 * window is active. */
void    jit_sync_live_for_dump(void);


