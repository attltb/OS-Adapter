#ifndef GUEST_COMMAND_H
#define GUEST_COMMAND_H

/*
 * Guest primitive operations — all host-callable equivalents of
 * x86 instructions operating on the guest virtual machine.
 *
 * Register access:  GET/SET_AX, GET/SET_AH, GET/SET_AL, ...
 * Memory access:    mem_read8/16/32/64, mem_write8/16/32/64
 * I/O port access:  inb, outb, inw, outw
 * CPU instructions: cli, sti, try_irq_dispatch
 */

#include <efi.h>
#include <string.h>   /* memcpy — mem_write_block · mem_read_block (§dma-bulk) */
#include "tools/debug/config.h"
#include "vm.h"

/* ================================================================== */
/* Guest register access macros                                        */
/*                                                                     */
/* x86 sub-register naming: AX/AH/AL, BX/BH/BL, CX/CH/CL, DX/DH/DL  */
/* All use the global vcpu pointer implicitly.                         */
/* RAX/RSP/RIP/RFLAGS go through the ops vtable (VMCS/VMCB-resident). */
/* RBX~RBP/RSI/RDI are software-saved in vcpu->gprs.                  */
/* ================================================================== */

/* The six software-saved GPRs (RBX/RCX/RDX/RSI/RDI/RBP) go through the ops
 * vtable so external consumers see the active backend's live register
 * file — while the JIT runs these resolve to its jit_cpu_t, not a stale
 * vcpu->gprs copy.  RAX/RSP keep their
 * dedicated VMCB/VMCS-resident ops (vcpu_rax / vcpu_set_rax).  _G/_S = the
 * indexed read/write; the sub-register macros below do the width masking. */
#define GPR_G(idx)       vcpu_gpr(vcpu, (idx))
#define GPR_S(idx, val)  vcpu_set_gpr(vcpu, (idx), (UINT64)(val))

/* --- Full 64-bit (save/restore, call16) --- */
#define GET_RAX()       vcpu_rax(vcpu)
#define SET_RAX(v)      vcpu_set_rax(vcpu, (v))

#define GET_RBX()       GPR_G(VM_GPR_RBX)
#define SET_RBX(v)      GPR_S(VM_GPR_RBX, (v))
#define GET_RCX()       GPR_G(VM_GPR_RCX)
#define SET_RCX(v)      GPR_S(VM_GPR_RCX, (v))
#define GET_RDX()       GPR_G(VM_GPR_RDX)
#define SET_RDX(v)      GPR_S(VM_GPR_RDX, (v))
#define GET_RSI()       GPR_G(VM_GPR_RSI)
#define SET_RSI(v)      GPR_S(VM_GPR_RSI, (v))
#define GET_RDI()       GPR_G(VM_GPR_RDI)
#define SET_RDI(v)      GPR_S(VM_GPR_RDI, (v))
#define GET_RBP()       GPR_G(VM_GPR_RBP)
#define SET_RBP(v)      GPR_S(VM_GPR_RBP, (v))

/* --- 32-bit (EAX, EBX, ...) --- */
#define GET_EAX()       ((UINT32)vcpu_rax(vcpu))
#define SET_EAX(v)      vcpu_set_rax(vcpu, (vcpu_rax(vcpu) & 0xFFFFFFFF00000000ULL) | (UINT32)(v))

#define GET_EBX()       ((UINT32)GPR_G(VM_GPR_RBX))
#define SET_EBX(v)      GPR_S(VM_GPR_RBX, (GPR_G(VM_GPR_RBX) & 0xFFFFFFFF00000000ULL) | (UINT32)(v))
#define GET_ECX()       ((UINT32)GPR_G(VM_GPR_RCX))
#define SET_ECX(v)      GPR_S(VM_GPR_RCX, (GPR_G(VM_GPR_RCX) & 0xFFFFFFFF00000000ULL) | (UINT32)(v))
#define GET_EDX()       ((UINT32)GPR_G(VM_GPR_RDX))
#define SET_EDX(v)      GPR_S(VM_GPR_RDX, (GPR_G(VM_GPR_RDX) & 0xFFFFFFFF00000000ULL) | (UINT32)(v))
#define GET_ESI()       ((UINT32)GPR_G(VM_GPR_RSI))
#define SET_ESI(v)      GPR_S(VM_GPR_RSI, (GPR_G(VM_GPR_RSI) & 0xFFFFFFFF00000000ULL) | (UINT32)(v))
#define GET_EDI()       ((UINT32)GPR_G(VM_GPR_RDI))
#define SET_EDI(v)      GPR_S(VM_GPR_RDI, (GPR_G(VM_GPR_RDI) & 0xFFFFFFFF00000000ULL) | (UINT32)(v))

/* --- 16-bit (AX, BX, CX, DX, SI, DI, BP) --- */
#define GET_AX()        ((UINT16)vcpu_rax(vcpu))
#define SET_AX(v)       vcpu_set_rax(vcpu, (vcpu_rax(vcpu) & ~(UINT64)0xFFFF) | (UINT16)(v))

#define GET_BX()        ((UINT16)GPR_G(VM_GPR_RBX))
#define SET_BX(v)       GPR_S(VM_GPR_RBX, (GPR_G(VM_GPR_RBX) & ~(UINT64)0xFFFF) | (UINT16)(v))
#define GET_CX()        ((UINT16)GPR_G(VM_GPR_RCX))
#define SET_CX(v)       GPR_S(VM_GPR_RCX, (GPR_G(VM_GPR_RCX) & ~(UINT64)0xFFFF) | (UINT16)(v))
#define GET_DX()        ((UINT16)GPR_G(VM_GPR_RDX))
#define SET_DX(v)       GPR_S(VM_GPR_RDX, (GPR_G(VM_GPR_RDX) & ~(UINT64)0xFFFF) | (UINT16)(v))
#define GET_SI()        ((UINT16)GPR_G(VM_GPR_RSI))
#define SET_SI(v)       GPR_S(VM_GPR_RSI, (GPR_G(VM_GPR_RSI) & ~(UINT64)0xFFFF) | (UINT16)(v))
#define GET_DI()        ((UINT16)GPR_G(VM_GPR_RDI))
#define SET_DI(v)       GPR_S(VM_GPR_RDI, (GPR_G(VM_GPR_RDI) & ~(UINT64)0xFFFF) | (UINT16)(v))
#define GET_BP()        ((UINT16)GPR_G(VM_GPR_RBP))
#define SET_BP(v)       GPR_S(VM_GPR_RBP, (GPR_G(VM_GPR_RBP) & ~(UINT64)0xFFFF) | (UINT16)(v))

/* --- 8-bit high (AH, BH, CH, DH) --- */
#define GET_AH()        ((UINT8)(vcpu_rax(vcpu) >> 8))
#define SET_AH(v)       vcpu_set_rax(vcpu, (vcpu_rax(vcpu) & ~(UINT64)0xFF00) | ((UINT64)(UINT8)(v) << 8))

#define GET_BH()        ((UINT8)(GPR_G(VM_GPR_RBX) >> 8))
#define SET_BH(v)       GPR_S(VM_GPR_RBX, (GPR_G(VM_GPR_RBX) & ~(UINT64)0xFF00) | ((UINT64)(UINT8)(v) << 8))
#define GET_CH()        ((UINT8)(GPR_G(VM_GPR_RCX) >> 8))
#define SET_CH(v)       GPR_S(VM_GPR_RCX, (GPR_G(VM_GPR_RCX) & ~(UINT64)0xFF00) | ((UINT64)(UINT8)(v) << 8))
#define GET_DH()        ((UINT8)(GPR_G(VM_GPR_RDX) >> 8))
#define SET_DH(v)       GPR_S(VM_GPR_RDX, (GPR_G(VM_GPR_RDX) & ~(UINT64)0xFF00) | ((UINT64)(UINT8)(v) << 8))

/* --- 8-bit low (AL, BL, CL, DL) --- */
#define GET_AL()        ((UINT8)vcpu_rax(vcpu))
#define SET_AL(v)       vcpu_set_rax(vcpu, (vcpu_rax(vcpu) & ~(UINT64)0xFF) | (UINT8)(v))

#define GET_BL()        ((UINT8)GPR_G(VM_GPR_RBX))
#define SET_BL(v)       GPR_S(VM_GPR_RBX, (GPR_G(VM_GPR_RBX) & ~(UINT64)0xFF) | (UINT8)(v))
#define GET_CL()        ((UINT8)GPR_G(VM_GPR_RCX))
#define SET_CL(v)       GPR_S(VM_GPR_RCX, (GPR_G(VM_GPR_RCX) & ~(UINT64)0xFF) | (UINT8)(v))
#define GET_DL()        ((UINT8)GPR_G(VM_GPR_RDX))
#define SET_DL(v)       GPR_S(VM_GPR_RDX, (GPR_G(VM_GPR_RDX) & ~(UINT64)0xFF) | (UINT8)(v))

/* --- Segment registers (ES, DS — via VMCS/VMCB) --- */
#define GET_ES()        vcpu_seg_sel(vcpu, VM_SEG_ES)
#define GET_DS()        vcpu_seg_sel(vcpu, VM_SEG_DS)

static inline void _set_seg_sel(vcpu_t *v, int which, UINT16 sel) {
    vm_seg_t s = v->ops->get_seg(v, which);
    s.selector = sel;
    s.base     = (UINT64)sel << 4;
    v->ops->set_seg(v, which, s);
}
#define SET_ES(v)       _set_seg_sel(vcpu, VM_SEG_ES, (UINT16)(v))
#define SET_DS(v)       _set_seg_sel(vcpu, VM_SEG_DS, (UINT16)(v))

/* ================================================================== */
/* Guest memory access (goes through per-page indirection table)       */
/* ================================================================== */

/* 게스트 RAM 의 128 B 줄 수 (RAM 크기 / 128) — JIT 장부·§pte-watch 의 범위.  0 = JIT 가 아직 안 섰다. */
extern UINT32  g_dc_maxline;
/* §pte-watch (jit/mmu.c) — 장치 TLB 항목이 기댄 PTE 가 사는 «프레임» 의 쓰기 금지.  표시된 프레임은 TLB 가 쓰기
 * 빠른 길을 안 준다(`TLB_FAST_W` 없음 → 쓰기 태그 NONE) — 그래서 그 프레임의 쓰기는 전부 C 느린 길이고, 거기서
 * 전부 여기(dc_note_write)를 지난다.  RAM 쓰기 빠른 길에는 검사가 하나도 없다. */
extern UINT32 g_pte_gen;                   /* 장치 항목의 감시 세대 — 32 비트 (TLB 항목 64 B 안에 내부 페이지 칸을 내려고).
                                             *   랩(≈43 억 번)은 `pte_gen_bump` 가 TLB 를 통째로 비워 끊는다 — 옛 세대가 다시 맞는 일이 없다. */
void tlb_flush_all(void);
static inline void pte_gen_bump(void)
{
    if (__builtin_expect(++g_pte_gen == 0u, 0)) { g_pte_gen = 1u; tlb_flush_xlate(); }
}
extern UINT8 *g_pte_framebits;             /* 1 bit/4K 프레임: 감시 중인 PTE 가 산다; NULL = 감시 꺼짐 */
void pte_watch_release(UINT32 frame_no);   /* 감시 프레임에 쓰기가 왔다 — 감시를 풀고 세대를 올린다 (jit/mmu.c) */
/* ★게스트 RAM 쓰기 알림 — C 쪽 모든 쓰기가 «쓴 뒤» 부른다 (JIT 의 빠른 쓰기는 코드 페이지·감시 프레임이면 태그로 느린
 *   길에 와서 여기를 지난다).  둘: §smc-guard 장부(코드 페이지 쓰기 → 블록 무효화·즉치 갱신) · §pte-watch(감시 중인
 *   PTE 프레임 쓰기 → 장치 항목 세대).  쓰기가 프레임을 걸치면 두 프레임 다 본다. */
extern UINT8 g_sg_rec;                         /* §smc-guard (jit_smcguard.inc) */
void sg_note_write(UINT32 gpa, UINT32 size);
extern UINT8 *g_ptw_bits;                      /* §ptw — 감시 중인 PD/PT 프레임 (jit/mmu.c); NULL = 꺼짐 */
void ptw_note_write(UINT32 gpa, UINT32 size);
extern UINT8 *g_sg_protbits;                   /* §smc-guard — 블록이 있는 페이지 (NULL = 장부가 아직 없다) */
extern UINT32 g_sg_prot_npg;
static inline void dc_note_write(UINT32 gpa, UINT32 size)
{
    /* §smc-guard — `sg_note_write` 는 보호 페이지 조각만 본다: 그 판정을 부르기 «전» 에 한다 (C 쓰기는 거의 다 보호 밖이다).
     *   세 프레임 넘게 걸친 런은 함수에 맡긴다. */
    if (__builtin_expect(g_sg_rec != 0, 0) && g_sg_protbits) {
        UINT32 p0 = gpa >> 12, p1 = (gpa + (size ? size - 1u : 0u)) >> 12;
        if (p1 > p0 + 1u || (p0 < g_sg_prot_npg && ((g_sg_protbits[p0 >> 3] >> (p0 & 7)) & 1u))
                         || (p1 < g_sg_prot_npg && ((g_sg_protbits[p1 >> 3] >> (p1 & 7)) & 1u)))
            sg_note_write(gpa, size);
    }
    if (__builtin_expect(g_ptw_bits != 0, 0)) {
        UINT32 f0 = gpa >> 12, f1 = (gpa + (size ? size - 1u : 0u)) >> 12, nf = g_dc_maxline >> 5;
        if (f1 > f0 + 1u || (f0 < nf && ((g_ptw_bits[f0 >> 3] >> (f0 & 7)) & 1u)) || (f1 < nf && ((g_ptw_bits[f1 >> 3] >> (f1 & 7)) & 1u)))
            ptw_note_write(gpa, size);                 /* 세 프레임 넘게 걸친 런은 함수가 프레임마다 본다 */
    }
    if (__builtin_expect(g_pte_framebits != 0, 0)) {
        UINT32 f0 = gpa >> 12, f1 = (gpa + (size ? size - 1u : 0u)) >> 12, nf = g_dc_maxline >> 5;
        for (UINT32 f = f0; f <= f1; f++)
            if (f < nf && (g_pte_framebits[f >> 3] & (1u << (f & 7)))) pte_watch_release(f);
    }
}

/* ★§hostw (12-15 · DESIGN-WINDOWS-PORT 할 일 1 ⓒ) — a guest-RAM write by a thread OTHER than the vCPU (the Windows doorbell
 *   thread · virtio).  dc_note_write's ledgers (§smc-guard blocks · §ptw · §pte-watch) are the vCPU's and take no lock, so
 *   such a writer only marks the 4 KB pages here (atomic) and rings the JIT doorbell; the vCPU folds the marks into the same
 *   «that range changed» notice the HV dirty log uses (jit_note_backing_change) — at every jit_run entry and at the JIT
 *   window's doorbell boundary (jit_service_exit_request).  guest_note_write = the one call a writer that may be on either
 *   thread makes: the vCPU gets dc_note_write as before. */
BOOLEAN host_on_vcpu_thread(void);
void    hostw_note(UINT32 gpa, UINT32 size);
void    hostw_fold(void);
extern volatile UINT32 g_hostw_any;
extern int g_hostw_force;                      /* HOSTW_FORCE=1 — the vCPU's own writes take the marked path too (시험: the fold) */
static inline void guest_note_write(UINT32 gpa, UINT32 size)
{
    if (__builtin_expect(!g_hostw_force, 1) && host_on_vcpu_thread()) dc_note_write(gpa, size);
    else hostw_note(gpa, size);
}

/* VGA activity recorder — see guest/vga/vga_trace.h.
 *
 * WHY HERE AND NOT AT AN APERTURE TRAP.  The recorder needs to see the guest's
 * VRAM writes, and the obvious way to get them (force the A0000 aperture to
 * trap) turned out to CHANGE WHAT IT MEASURED: with the trap forced, a settled
 * Windows desktop came out tiled while the same build without it was clean.
 * An instrument that perturbs its subject is not an instrument.
 *
 * The JIT already funnels every guest write through mem_write8/16/32/64 —
 * that is what dc_note_write above hooks — so the write stream is observable
 * with no mapping change at all: the aperture stays exactly as the guest
 * arranged it, direct or trapped, and we watch the funnel instead.  It also
 * reaches what a legacy-aperture trap never could: VBE banked and LFB linear
 * writes, i.e. the Duke3D VESA path.
 *
 * g_vgatr_gpa is NULL while the recorder is disarmed → one predictable branch,
 * the same shape (and cost) as the decode-cache hook. */
extern void (*g_vgatr_gpa)(UINT32 gpa, UINT32 size);
static inline void vgatr_note_write(UINT32 gpa, UINT32 size)
{
    if (__builtin_expect(g_vgatr_gpa != 0, 0)) g_vgatr_gpa(gpa, size);
}

/* §pwatch — 게스트 «물리» 쓰기 감시 (`PWATCH=<gpa hex>[:<len hex>]`, guest/debug/wwatch.c).  wwatch 는 선형·JIT 깔때기만 보고
 *   다른 선형 별칭(페이징 아래 PM 코드) · 암시적 스택 · 전달 프레임 · TSS 를 못 본다 — 그 쓰기는 전부 여기(mem_write*)나 이웃
 *   자리(lmem_put_core fast · REP 런 · TSS 일괄)로 물리 주소를 들고 온다.  무장하면 §store-native 도 꺼서 인라인 저장이 깔때기로
 *   온다.  꺼져 있으면 예측되는 분기 하나. */
extern UINT32 g_pwatch_lo, g_pwatch_hi;
void pwatch_hit(UINT32 gpa, UINT32 w, UINT64 val, const char *via);
static inline BOOLEAN pwatch_in(UINT32 gpa, UINT32 w)
{
    return __builtin_expect(g_pwatch_hi != 0, 0) && gpa < g_pwatch_hi && gpa + w > g_pwatch_lo;
}
static inline void pwatch_note(UINT32 gpa, UINT32 w, UINT64 val, const char *via)
{
    if (pwatch_in(gpa, w)) pwatch_hit(gpa, w, val, via);
}

/* True iff an N-byte access at gpa lies entirely within mapped guest RAM.  The
 * page table guest_pages[] is sized to g_guest_num_pages (= guest RAM); an access
 * beyond it would index the pointer table OUT OF BOUNDS and dereference a garbage
 * host pointer — arbitrary hypervisor-memory corruption (the LEA-wild-EA crash).
 * Under hardware VM execution EPT/NPT traps such accesses (→ NPF); the
 * JIT's accessors have no hardware guard, so bound them here.  Uses 64-bit
 * arithmetic on the last byte so a high gpa can't wrap the bound.  OOB resolves
 * through the guest_himap_* range table (NPT-mapped pages above RAM: SeaBIOS high
 * alias, VBE LFB, option ROMs — vm.h); a genuinely unmapped gpa reads 0 / drops
 * the write (a faithful #GP/#PF is a later refinement). */
static inline BOOLEAN gpa_in_ram(UINT32 gpa, UINT32 size)
{
    return (((UINT64)gpa + size - 1) >> GUEST_PAGE_SHIFT) < g_guest_num_pages;
}

static inline UINT8 mem_read8(UINT32 gpa)
{
    if (__builtin_expect(!gpa_in_ram(gpa, 1), 0))
        return (UINT8)guest_himap_read(gpa, 1);
    return guest_pages[gpa >> GUEST_PAGE_SHIFT][gpa & 0xFFF];
}

static inline UINT16 mem_read16(UINT32 gpa)
{
    if (__builtin_expect(!gpa_in_ram(gpa, 2), 0))
        return (UINT16)guest_himap_read(gpa, 2);
    return *(UINT16 *)(guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFF));
}

static inline UINT32 mem_read32(UINT32 gpa)
{
    if (__builtin_expect(!gpa_in_ram(gpa, 4), 0))
        return (UINT32)guest_himap_read(gpa, 4);
    return *(UINT32 *)(guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFF));
}

static inline UINT64 mem_read64(UINT32 gpa)
{
    if (__builtin_expect(!gpa_in_ram(gpa, 8), 0))
        return guest_himap_read(gpa, 8);
    return *(UINT64 *)(guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFF));
}

static inline void mem_write8(UINT32 gpa, UINT8 val)
{
    vgatr_note_write(gpa, 1);
    pwatch_note(gpa, 1, val, "mem_write");
    if (__builtin_expect(!gpa_in_ram(gpa, 1), 0)) {
        guest_himap_write(gpa, 1, val);
        return;
    }
    guest_pages[gpa >> GUEST_PAGE_SHIFT][gpa & 0xFFF] = val;
    dc_note_write(gpa, 1);
}

/* ★§dma-bulk (12-05) — 장치 DMA 용 덩어리 복사: RAM 페이지는 조각마다 memcpy 한 번 · 쓰기 알림 (vgatr · pwatch · dc_note_write) 도 조각마다
 *   한 번 · RAM 밖 페이지는 mem_write8/mem_read8 그대로.  바이트마다 mem_write8 이면 JIT 이 한 번 돈 뒤 (§smc-guard · §ptw 비트) 바이트마다
 *   비트 검사가 붙는다 — virtio-blk 1 MB 읽기가 HV 에서 0.66 → 1.0 s 였다 (DESIGN-HYBRID §5.25 · virtio 는 §vio-bulk). */
static inline void mem_write_block(UINT32 gpa, const UINT8 *s, UINT32 n)
{
    while (n) {
        UINT32 k = 4096u - (gpa & 0xFFFu); if (k > n) k = n;
        if (gpa_in_ram(gpa, k)) {
            vgatr_note_write(gpa, k);
            pwatch_note(gpa, k, s[0], "mem_write");
            memcpy(guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFFu), s, k);
            dc_note_write(gpa, k);
        } else for (UINT32 i = 0; i < k; i++) mem_write8(gpa + i, s[i]);
        gpa += k; s += k; n -= k;
    }
}
static inline void mem_read_block(UINT32 gpa, UINT8 *d, UINT32 n)
{
    while (n) {
        UINT32 k = 4096u - (gpa & 0xFFFu); if (k > n) k = n;
        if (gpa_in_ram(gpa, k)) memcpy(d, guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFFu), k);
        else for (UINT32 i = 0; i < k; i++) d[i] = mem_read8(gpa + i);
        gpa += k; d += k; n -= k;
    }
}

static inline void mem_write16(UINT32 gpa, UINT16 val)
{
    vgatr_note_write(gpa, 2);
    pwatch_note(gpa, 2, val, "mem_write");
    if (__builtin_expect(!gpa_in_ram(gpa, 2), 0)) {
        guest_himap_write(gpa, 2, val);
        return;
    }
    *(UINT16 *)(guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFF)) = val;
    dc_note_write(gpa, 2);
}

static inline void mem_write32(UINT32 gpa, UINT32 val)
{
    vgatr_note_write(gpa, 4);
    pwatch_note(gpa, 4, val, "mem_write");
    if (__builtin_expect(!gpa_in_ram(gpa, 4), 0)) {
        guest_himap_write(gpa, 4, val);
        return;
    }
    *(UINT32 *)(guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFF)) = val;
    dc_note_write(gpa, 4);
}

static inline void mem_write64(UINT32 gpa, UINT64 val)
{
    vgatr_note_write(gpa, 8);
    pwatch_note(gpa, 8, val, "mem_write");
    if (__builtin_expect(!gpa_in_ram(gpa, 8), 0)) {
        guest_himap_write(gpa, 8, val);
        return;
    }
    *(UINT64 *)(guest_pages[gpa >> GUEST_PAGE_SHIFT] + (gpa & 0xFFF)) = val;
    dc_note_write(gpa, 8);
}

/* ================================================================== */
/* Guest CPU instruction wrappers                                      */
/*                                                                     */
/* Host-callable equivalents of x86 CLI/STI, operating on guest        */
/* RFLAGS.IF and servicing pending IRQs with real-hardware semantics.  */
/* Used by BIOS handlers and virtual device code.                      */
/* ================================================================== */

/* Set guest RFLAGS.IF = 1 and immediately dispatch any pending IRQ,
 * matching real STI behavior where the next instruction boundary
 * services the highest-priority pending interrupt. */
void sti(void);

/* Set guest RFLAGS.IF = 0.  No dispatch; future injections are gated
 * by the IF check until a subsequent sti(). */
void cli(void);

/* Check for pending guest IRQs and dispatch if guest IF is enabled.
 * Virtual device callbacks (pit_tick, i8042_typematic_tick, etc.)
 * call this after pic_raise_irq() to let the raised IRQ fire
 * immediately if the guest can accept it.  Reentrance-safe. */
void try_irq_dispatch(void);

/* BSP-only fast path (skips the host-LAPIC apic_is_bsp() guard).  Only
 * call from a context guaranteed to run on the BSP, e.g. the vcpu_run
 * loop. */
void try_irq_dispatch_bsp(void);

/* Kick the vCPU (run-loop) thread out of KVM_RUN so it services + injects a
 * freshly-raised async IRQ at once (QEMU cpus_kick_thread parity).  Called by
 * pic_spark_irq from device/worker threads.  Real impl: src/timer_timerfd.c
 * (KVM_PREEMPT_SIG tgkill); bare metal: an APIC IPI to the BSP. */
void bsp_kick(void);
/* §notify (timer_timerfd.c) — vCPU 층이 «지금 JIT 창이 경계에서 초인종을 본다» 를 알린다.
 * TRUE 인 동안 bsp_kick 은 초인종만 세우고 신호·eventfd 를 생략한다.  vCPU 스레드만 부른다. */
void bsp_doorbell_live(BOOLEAN on);
/* TRUE if the caller is the run-loop (vCPU) thread — see timer_timerfd.c. */
BOOLEAN bsp_is_vcpu_thread(void);

/* Is the current execution context the bootstrap processor?  IRQ dispatch is
 * BSP-bound (the guest vCPU runs on the BSP).  On the single-vCPU Linux/KVM
 * pivot this is always TRUE; kept as the seam for a future multi-vCPU host.
 * Defined by the host entry (was driver/apic.c on bare metal). */
BOOLEAN apic_is_bsp(void);

/* Gate for sti()/cli()/try_irq_dispatch(): until this is enabled
 * (by vcpu_session on entry), calls are silent no-ops. */
void guest_cpu_mark_runnable(BOOLEAN runnable);

/* TEMP causal test: suppress all guest IRQ injection (pending IRQ stays latched
 * in the PIC).  chk-cmd jit-noirqinj on|off. */
void dbg_set_suppress_irq_inj(BOOLEAN on);

#endif /* GUEST_COMMAND_H */
