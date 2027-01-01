#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* mremap · MREMAP_* (§a20-alias) */
#endif
/*
 * kvm.c — Linux/KVM backend for the vm_ops_t abstraction.
 *
 * Third peer of svm.c (AMD VMCB) / vmx.c (Intel VMCS): implements the 45-member
 * vm_ops vtable on top of the Linux /dev/kvm userspace-VMM interface.  Part of
 * the bare-metal -> thin-Linux+KVM pivot (docs/platform/DESIGN-LINUX-KVM-PIVOT.md §5).
 *
 * Status: PHASE 2 (in progress).  Built and exercised ONLY by the dev-box
 * (tools/kvm-harness/) as an ordinary hosted Linux program — NOT yet wired
 * into the freestanding EFI Makefile (that integration is phase 3, when the
 * app's entry point becomes a Linux main()).  Members the dev-box does not yet
 * exercise are implemented to the best of the KVM contract and marked TODO
 * where a later increment must verify them against real guest behavior.
 *
 * Architecture notes that pin several design choices:
 *  - NO in-kernel irqchip / no in-kernel LAPIC: the PIC/PIT/APIC are emulated
 *    guest-side (our device models), so interrupt injection uses KVM_INTERRUPT
 *    and the interrupt window is kvm_run.request_interrupt_window — the
 *    userspace-irqchip path, matching how svm/vmx drive our software PIC.
 *  - Segment attributes are presented in the SAME VMCB-compressed encoding the
 *    HWST exchange format uses (D/B at bit 10).  So seg_db_bit = 10 and
 *    seg_attrib_is_hwst = TRUE — the JIT and snapshot marshaller treat
 *    a KVM vcpu's segments exactly like an SVM one, maximizing reuse.
 *  - Register/segment state is cached in the backend struct and synced to the
 *    kernel around KVM_RUN (flush dirty before entry, refill after exit), the
 *    moral equivalent of svm/vmx reading/writing the live VMCB/VMCS.
 */

#include "tools/hyb_meter.h"           /* §hyb-meter */
#include "tools/serial.h"     /* serial_printf */
#include "tools/debug/debug_printf.h"   /* DBG_CLASSES gates */
#include "guest/debug/trap.h"           /* §hw-trap — TRAP=hwatch·hrwatch·hexec */
#include "vm.h"
#include "guest/a20.h"
#include "guest/command.h"       /* mem_read8 — kvm_io_is_string */
#include "guest/ioport.h"        /* §pit-fuse — ioport_dispatch */
#include "guest/mmio.h"          /* mmio_region_index — INTERNAL_ERROR post-mortem */
#include "guest/cpu/x86/simd_mmio.h"   /* §simd-mmio — shared with WHPX */
#include "guest/cpu/x86/msr_emu.h"  /* msr_emu_owns — the MSR filter is derived from the model */
#include "guest/irq/lapic.h"        /* A2 — the APIC base KVM keeps must match ours (its CPUID.APIC follows it) */
#include "guest/irq/apic_bus.h"     /* §split-irqchip — who holds the local APIC */
#include "guest/irq/kirq.h"         /* §kirq — the 8259 pair + 8254 in the kernel */
#include "guest/irq/ioapic.h"       /* §split-irqchip — ioapic_eoi from KVM_EXIT_IOAPIC_EOI */
#include "guest/irq/vapic.h"        /* §split-irqchip — vapic_tpr_access from KVM_EXIT_TPR_ACCESS */
#include "guest/machine.h"          /* §split-irqchip — has_lapic */
#include "guest/cpu/x86/cpu_mode.h"  /* §split-irqchip — vcpu_cpu */
#include "kvm.h"
#include "tools/timer.h"   /* timer_hw_consume_preempt — §2.4 step 2 drain */
#include "tools/tsc.h"     /* tsc_per_us — host rate when KVM will not say */
#include "guest/cpu/x86/cpu_clock.h"   /* §guest-tsc — gtsc_bind / gtsc_offset_stale */

#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <cpuid.h>
#include <pthread.h>   /* §kstat-dump */
#include <time.h>

/* The guest-device serialization lock (kvm_guest_lock / kvm_lock_enabled) lives
 * in guest/dev_lock.c — it guards PIC/i8042/PIT state this facility backend has
 * no knowledge of.  The lock.h shim externs it; nothing here references it. */

/* ================================================================== */
/* Per-vCPU backend state (stashed in vcpu->backend)                   */
/* ================================================================== */

typedef struct {
    int                 vcpufd;
    struct kvm_run     *run;          /* mmap'd KVM_RUN communication page */
    size_t              run_size;

    /* Cached architectural state, synced around KVM_RUN. */
    struct kvm_regs     regs;
    struct kvm_sregs    sregs_;       /* ★읽고 쓰기는 SR(k) 로만 — §sregs-lazy 면 «쓸 때» 가져온다 */
    BOOLEAN             sregs_stale;  /* §sregs-lazy — sregs_ 를 마지막 KVM_RUN 뒤로 아직 안 가져왔다 */
    BOOLEAN             regs_dirty;
    BOOLEAN             sregs_dirty;
    /* ★디버그 레지스터 (DR0-3 · DR6 · DR7) — KVM_GET/SET_DEBUGREGS 로 왕복한다 (2026-09-12).
     *   전에는 `get_dr6/dr7` 이 TODO 스텁(0)이라 JIT 축의 MOV DR6/DR7 이 «아무것도 안 했고»,
     *   tcpudr 이 HEAD 부터 붉었다 (`mov ebx, dr6` 의 되읽기 0 vs 실리콘 0xFFFF0FF0).
     *   DR0-3 은 `vcpu_t.dr[]` 그림자와 여기 `dbg.db[]` 를 pull/push 에서 맞춘다 — HV 축의
     *   네이티브 MOV DR0-3 도 이제 그림자에 보인다. */
    struct kvm_debugregs dbg;
    BOOLEAN             dbg_dirty;
    /* §sync-regs — exit 마다의 GET_REGS · GET_SREGS · GET_DEBUGREGS ioctl 세 개 (Voodoo 폭풍에서 exit 당 ≈2.4 µs) 대신
     *   커널이 run 페이지에 실어 주는 사본 (KVM_CAP_SYNC_REGS) 을 읽는다.  디버그 레지스터는 거기 없으므로 «쓸 때» 가져온다.
     *   sync_ok   = run->s.regs 가 마지막 KVM_RUN 이 돌아온 때의 커널 상태이고 그 뒤 아무것도 커널 상태를 안 바꿨다.
     *   dbg_stale = dbg 를 그 KVM_RUN 뒤로 아직 안 가져왔다.
     *   dr_seen   = pub->dr[] 를 마지막으로 맞춘 값 — 다르면 누가 (JIT MOV DR · 리셋 · 스냅샷) 써 넣은 것이다.
     *   state_pushed = SET_REGS/SREGS/DEBUGREGS 를 보냈다 — guest debug 를 다시 건다 (§gdbg-cache). */
    BOOLEAN             sync_ok;
    BOOLEAN             dbg_stale;
    UINT64              dr_seen[4];
    BOOLEAN             state_pushed;
    /* §guest-tsc — KVM can take the guest TSC offset verbatim (KVM_VCPU_TSC_OFFSET,
     * Linux 5.16+).  Without it the offset goes in as an MSR 0x10 write, which the
     * kernel re-derives from its own host TSC read — close, not exact. */
    BOOLEAN             tsc_offset_attr;
    vcpu_t             *pub;          /* 되가리킴 — `vcpu_t.dr[]` 그림자를 맞추려고 */

    /* Guest FPU image in the HWST-canonical fxsave layout (512 bytes, 16-aligned).
     * KVM exposes FPU via struct kvm_fpu (a different layout); fpu_area() returns
     * this buffer and we marshal to/from kvm_fpu in save/load_hw_state. */
    UINT8 __attribute__((aligned(16))) fxsave[512];

    /* Pending software-injected event (set by inject_event/set_event, applied
     * to the kernel at the next vmrun via KVM_INTERRUPT / KVM_SET_VCPU_EVENTS). */
    vm_event_t          pend_event;
    vm_vintr_t          pend_vintr;
} kvm_vcpu_t;

/* The VM file descriptor and the /dev/kvm handle are process-global (one VM). */
static int     g_kvm_fd  = -1;
static int     g_vm_fd   = -1;
/* ★§hv-coalesce (2026-11-22) — KVM coalesced MMIO.  등록한 구역의 «쓰기» 는 exit 없이 커널이 vCPU 의 링에 쌓고 게스트는 계속
 *   돈다 (읽기는 여전히 exit).  KVM_RUN 이 돌아올 때마다 — 그 exit 를 처리하기 «전» 에 — 링을 순서대로 비워 장치에 준다.  그래서
 *   읽기 · 포트 · 인터럽트 주입 · 스냅샷 · 엔진 전환은 늘 앞선 쓰기를 다 본 뒤다 (QEMU 가 VGA 창에 쓰는 것과 같은 장치).
 *   구역 = 장치가 «쓰기만으로는 게스트에 되돌려 줄 것이 없는» 창: VGA 창 A0000–BFFFF (평면 쓰기 · 은행 창 · S3 옛 MMIO).
 *   ★예외 = Cirrus BitBLT 레지스터 창 B8000–BBFFF (§cl-blt-order · cirrus_update_mmio): 시작 쓰기가 LFB 를 덫으로 바꾼다.
 *   `HV_COALESCE=0` 이면 끔 (대조축). */
static struct kvm_coalesced_mmio_ring *g_cm_ring;
static BOOLEAN g_cm_ide;   /* §ide-coalesce */
static UINT32 g_cm_max;
static UINT64 g_cm_n;
static BOOLEAN g_cm_pio, g_cm_seqgc;
/* ★§hv-coalesce — 시퀀서 · 그래픽 제어기 (3C4–3C5 · 3CE–3CF) 의 쓰기 일부는 «매핑» 을 바꾼다 (SR04 chain-4 · GR06 창 · 카드의 은행 ·
 *   Cirrus GR31 의 LFB 덫).  링에 쌓인 동안 게스트가 «RAM 으로 매핑된» 곳에 바로 쓰면 옛 매핑으로 간다.  그래서 이 넷은
 *   (1) VGA 창 A0000–BFFFF 에 RAM 매핑이 하나도 없고 (창 쓰기도 같은 링 — 순서가 지켜진다) (2) 카드가 Cirrus 가 아닐 때만 묶는다.
 *   S3 · 표준 VGA 의 은행·LFB 는 CRTC (3D4/3D5 — 안 묶음) 가 정한다.  슬롯을 다시 짤 때마다 맞춘다. */
static void kvm_cm_seqgc_update(void);
void kvm_coalesced_drain(vcpu_t *v);
static BOOLEAN g_smm_as;   /* SMM + multi-AS supported → mirror slots into AS1 */

#define KVM_SMM_ADDR_SPACE (1u << 16)   /* slot field: address-space id in bits 16+ */
static int g_vcpu_mmap_size = 0;

static inline kvm_vcpu_t *KV(vcpu_t *v) { return (kvm_vcpu_t *)v->backend; }

/* ================================================================== */
/* Guest physical memory = KVM slots (DESIGN-LINUX-KVM-PIVOT.md §3)     */
/*                                                                     */
/* vm_ops set_page_perm/remap_page change a single 4KB page's backing  */
/* host page and R/W/X perms.  KVM grants perms per-SLOT, not per-page, */
/* so we keep a per-page shadow over the managed RAM window and, before */
/* each KVM_RUN, coalesce adjacent pages that share (kind, contiguous   */
/* host backing) into the minimum set of KVM slots.  Our callers always */
/* sweep contiguous regions (PAM shadow, VGA window, SMRAM, LFB), so a  */
/* handful of slots cover everything (KVM's limit is 509+).            */
/*                                                                     */
/* The tri-state (read,write,exec) collapses to KVM's 3 slot patterns:  */
/*   read && write   -> normal slot (RWX; KVM has no per-slot NX knob,   */
/*                      so exec is best-effort — harmless for our        */
/*                      real-mode / V86 / BIOS guests)                  */
/*   read && !write  -> KVM_MEM_READONLY  (reads direct, writes -> MMIO) */
/*   !read           -> no slot           (every access -> MMIO trap)    */
/* ================================================================== */

enum { PG_TRAP = 0, PG_RO = 1, PG_RAM = 2 };

typedef struct {
    void  *hva;     /* host backing for this guest page (NULL when never mapped) */
    UINT8  kind;    /* PG_TRAP / PG_RO / PG_RAM */
} kvm_page_t;

static kvm_page_t *g_pagemap;          /* [0 .. g_managed_pages)                 */
static UINT64      g_managed_pages;    /* size of the managed window, in pages   */
static BOOLEAN     g_slots_dirty;      /* page map changed -> rebuild before run  */
static BOOLEAN     g_region_dirty;     /* §region-lazy — LFB 슬롯을 진입 전에 맞춘다 */
static void        kvm_apply_region(void);
static void        kvm_region_hole_note(UINT64 page, BOOLEAN present);
static BOOLEAN     g_dirty_log;        /* KVM_MEM_LOG_DIRTY_PAGES on RAM slots     */
#define KVM_REGION_SLOT   400u   /* < KVM_USER_MEM_SLOTS(509+), > any rebuild slot (kvm_apply_region; 400-414 — VM_MAP_REGIONS × pieces) */

/* Record of the slots emitted by the last rebuild, so a gpa can be mapped back
 * to its slot + page index for KVM_GET_DIRTY_LOG. */
typedef struct { UINT64 gpa; UINT64 npages; UINT32 slot; UINT8 kind; } kvm_slotdesc_t;
static kvm_slotdesc_t g_slotdesc[64];
static UINT32         g_slotdesc_n;

/* Sparse map for pages ABOVE the managed RAM window (g_pagemap only covers
 * 0..g_managed_pages).  The system ROM is aliased near the top of 32-bit space
 * (SeaBIOS high alias 0xFFFC0000..0xFFFFFFFF, bios_init), and a flat pagemap to
 * 4 GiB would be wasteful — so above-window remaps land here and rebuild emits
 * coalesced slots for them, mirroring the bare-metal guest_himap model. */
typedef struct { UINT64 gpa; void *hva; UINT8 kind; } kvm_hipage_t;
static kvm_hipage_t g_himap[128];
static UINT32       g_himap_n;

#define KVM_PAGE_SIZE   0x1000u

/* Find (or create) the high-map entry for a page-aligned gpa. NULL if full. */
static kvm_hipage_t *kvm_himap_entry(UINT64 gpa)
{
    for (UINT32 i = 0; i < g_himap_n; i++)
        if (g_himap[i].gpa == gpa) return &g_himap[i];
    if (g_himap_n >= sizeof g_himap / sizeof g_himap[0]) return NULL;
    g_himap[g_himap_n] = (kvm_hipage_t){ .gpa = gpa, .hva = NULL, .kind = PG_TRAP };
    return &g_himap[g_himap_n++];
}

static UINT8 kvm_perm_kind(BOOLEAN read, BOOLEAN write)
{
    if (!read)  return PG_TRAP;
    if (!write) return PG_RO;
    return PG_RAM;
}

/* Emit one slot, mirrored into the SMM address space (AS1) when native SMM is
 * available so KVM's in-kernel SMM (which runs in AS1) sees the same memory. */
static void kvm_emit_slot(UINT32 slot, UINT32 flags, UINT64 gpa, UINT64 size, void *hva)
{
    struct kvm_userspace_memory_region region = {
        .slot = slot, .flags = flags, .guest_phys_addr = gpa,
        .memory_size = size, .userspace_addr = (UINT64)(uintptr_t)hva,
    };
    if (ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0)
        perror("KVM_SET_USER_MEMORY_REGION(rebuild)");
    /* AS1 (the SMM-time view) gets the same mapping EXCEPT inside the legacy
     * SMRAM window — kvm_emit_smram_slot() owns 0xA0000-0xBFFFF there, and two
     * overlapping slots in one address space are rejected. */
    if (g_smm_as && !(gpa < 0xC0000 && gpa + size > 0xA0000)) {
        region.slot = slot | KVM_SMM_ADDR_SPACE;
        if (ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0)
            perror("KVM_SET_USER_MEMORY_REGION(smm)");
    }
}

/* AS1's legacy SMRAM window: 0xA0000-0xBFFFF is main DRAM while the CPU is in
 * SMM, whatever AS0 shows there.
 *
 * ★This must NOT be derived from the AS0 slot list, which is what it used to be.
 * kvm_rebuild_slots emits no slot at all for a PG_TRAP page, so the moment the
 * VGA model claimed that aperture the SMM view lost its backing too — and KVM's
 * enter_smm() writes the 512-byte save state to SMBASE+0xFE00 *after* switching
 * to AS1.  With SMBASE relocated into the window (the period BIOS does this
 * during POST), that write lands on a hole, and the failure path is
 * kvm_vm_dead() — which, unlike KVM_BUG_ON, prints NOTHING.  The only symptom is
 * that every later vcpu ioctl returns -EIO.
 *
 * Measured on the real Award ROM axis: the SMI at APM cmd=0x50 saw
 * A0000/AF000 kind=RAM and completed; the next one (cmd=0x80, after the VBIOS
 * had trapped the aperture) saw kind=TRAP and killed the VM.  AS1 is only ever
 * consulted while in SMM, so this mapping is unconditional — no SMRAM-open
 * gating, exactly as the bare-metal smm.c overlay behaves. */
static void kvm_emit_smram_slot(UINT32 slot)
{
    if (!g_smm_as || !guest_mem_base) return;
    struct kvm_userspace_memory_region region = {
        .slot            = slot | KVM_SMM_ADDR_SPACE,
        .guest_phys_addr = 0xA0000,
        .memory_size     = 0x20000,
        .userspace_addr  = (UINT64)(uintptr_t)(guest_mem_base + 0xA0000),
    };
    if (ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0)
        perror("KVM_SET_USER_MEMORY_REGION(smram)");
}

/* Coalesce the page map into KVM slots — as a DIFF against what the last rebuild
 * emitted.  Called from vmrun when g_slots_dirty.
 *
 * ★Only the slots that actually differ are deleted and re-created.  It used to tear
 * down every slot it had emitted (128 MB RAM included, both address spaces) and
 * emit the whole set again on every page change — and a memslot ioctl is not
 * cheap: the kernel zaps that slot's EPT and synchronises before it returns, and
 * the guest re-faults its whole working set afterwards.  Cirrus packed-SVGA bank
 * switching remaps the 0xA0000 window's 16 pages on every switch, so each switch
 * paid that in full: measured 2.9-4.8 ms per GR09 write exit on the HV axis (EW
 * Snake's dotted focus box, ~500 switches = ~1 s; 86Box draws it at once).
 *
 * The desired set is computed by the same rules, in the same order, as before;
 * a slot equal in (gpa, size, hva, flags, address-space form) to one already in
 * the kernel keeps its number untouched.  Deletions go first, so a new slot can
 * never overlap one that is about to go away (KVM rejects overlaps within an
 * address space), and kept slots belong to the new, non-overlapping set. */
typedef struct {
    UINT64 gpa, size; void *hva; UINT32 flags; UINT8 kind;
    UINT8  smram;                       /* the AS1-only legacy SMRAM slot */
    UINT32 slot;
} kvm_slotwant_t;
#define KVM_MAX_DYN_SLOTS 128u          /* < KVM_REGION_SLOT (400) */
static kvm_slotwant_t g_have[KVM_MAX_DYN_SLOTS];
static UINT32         g_have_n;

static BOOLEAN kvm_slot_same(const kvm_slotwant_t *a, const kvm_slotwant_t *b)
{
    return a->gpa == b->gpa && a->size == b->size && a->hva == b->hva &&
           a->flags == b->flags && a->smram == b->smram;
}
static BOOLEAN kvm_slot_has_as1(const kvm_slotwant_t *w)
{
    /* AS1 mirror rule of kvm_emit_slot: everything but the legacy SMRAM window. */
    return g_smm_as && !(w->gpa < 0xC0000 && w->gpa + w->size > 0xA0000);
}
/* ══ §hyb-dirty — KVM 더티 로그로 «HV 가 쓴 페이지» 를 JIT 에 넘긴다 (DESIGN-HYBRID §3 · 전환 비용) ══════════════════════
 *   HV 구간 뒤 JIT 진입이 «전부 무효» (세대 올리기) 대신 쓰인 페이지만 `jit_note_backing_change` 로 알린다 (run.c).
 *   ★슬롯을 지우면 그 슬롯의 더티 비트가 사라진다 — 지우기 직전에 거둬 g_dl_pend 에 둔다 (kvm_slot_delete).
 *   ★슬롯의 호스트 주소가 gpa 와 어긋날 수 있다 (§a20-hma: A20 이 닫히면 HMA 슬롯이 0–64 KB 의 호스트 페이지) — 더러운
 *   페이지는 «호스트 주소 → 게스트 RAM 페이지» 로 되짚는다.  RAM 밖 (ROM 별칭 등) 은 버린다.  SMM 주소 공간 (AS1) 은 안 본다. */
static UINT64 *g_dl_bm;  static size_t g_dl_cap;             /* KVM_GET_DIRTY_LOG 버퍼 (워드) */
static UINT64 *g_dl_pend; static UINT64 g_dl_pend_pages;     /* 지운 슬롯에서 거둔 페이지 (게스트 RAM 페이지 비트) */
static UINT64 g_dl_harvests, g_dl_pages_total;
extern UINT8 *guest_mem_base;
static UINT64 *g_dl_hi; static UINT32 g_dl_hi_n, g_dl_hi_cap;   /* §dl-backing — 관리 범위 위 GPA (주소로 보관) */
static void dl_page(UINT64 rp, void (*cb)(UINT64, void *), void *arg)
{
    if (rp >= g_managed_pages) {
        if (rp >= (1ull << 32) / KVM_PAGE_SIZE) return;
        if (cb) { cb(rp * KVM_PAGE_SIZE, arg); return; }
        if (g_dl_hi_n == g_dl_hi_cap) {
            UINT32 nc = g_dl_hi_cap ? g_dl_hi_cap * 2 : 64; UINT64 *nb = (UINT64 *)realloc(g_dl_hi, nc * 8);
            if (!nb) return; g_dl_hi = nb; g_dl_hi_cap = nc;
        }
        g_dl_hi[g_dl_hi_n++] = rp;
        return;
    }
    if (cb) { cb(rp * KVM_PAGE_SIZE, arg); return; }
    if (!g_dl_pend) { g_dl_pend_pages = g_managed_pages; g_dl_pend = (UINT64 *)calloc((g_dl_pend_pages + 63) / 64, 8); if (!g_dl_pend) return; }
    g_dl_pend[rp / 64] |= 1ull << (rp % 64);
}
/* 슬롯 하나의 더티 비트를 가져와 (KVM 이 비우고 다시 쓰기 보호) 페이지마다 cb — cb 가 NULL 이면 g_dl_pend 에 모은다.  반환 = 페이지 수 */
/* ★§a20-alias (2026-11-22) — HMA 슬롯은 RAM 을 직접 가리키지 않고 64 KB «별칭 창» H 를 가리킨다.  H 는 게스트 RAM (shmem)
 *   의 같은 물리 페이지를 mremap(old_size 0) 으로 한 번 더 매핑한 것 — A20 이 열리면 [1 MB, 1 MB + 64 KB), 닫히면 [0, 64 KB).
 *   게이트 토글 = H 를 다른 쪽으로 다시 끼우기 (mremap 한 번) — KVM 은 MMU notifier 로 그 64 KB 만 비운다.  슬롯 ioctl ·
 *   SRCU 동기화가 없다 (슬롯 지우기·만들기는 토글 한 번에 ~120 µs — msdoskr 부팅의 HIMEM 구간이 1 초에 수천 번 토글한다).
 *   두 쪽 페이지가 모두 «그 자리의 RAM» 일 때만 (PAM · 덫이 끼면 슬롯 길).  `HV_A20_ALIAS=0` 이면 끔. */
extern UINT8 *guest_mem_base;
static UINT8 *g_hma_h, *g_hma_tgt;
static UINT64 g_hma_retargets;
#define KVM_HMA_LO_PG_ (0x100000u / KVM_PAGE_SIZE)
#define KVM_HMA_HI_PG_ (0x110000u / KVM_PAGE_SIZE)
static BOOLEAN hma_retarget(BOOLEAN a20_off)
{
    UINT8 *t = guest_mem_base + (a20_off ? 0 : 0x100000);
    if (t == g_hma_tgt) return TRUE;
    if (mremap(t, 0, 0x10000, MREMAP_MAYMOVE | MREMAP_FIXED, g_hma_h) == MAP_FAILED) { perror("mremap(§a20-alias)"); return FALSE; }
    g_hma_tgt = t; g_hma_retargets++;
    return TRUE;
}
static UINT64 dl_harvest(const kvm_slotwant_t *w, void (*cb)(UINT64, void *), void *arg)
{
    if (w->smram || !(w->flags & KVM_MEM_LOG_DIRTY_PAGES) || !guest_mem_base) return 0;
    UINT64 np = w->size / KVM_PAGE_SIZE, words = (np + 63) / 64;
    if (words > g_dl_cap) { UINT64 *nb = (UINT64 *)realloc(g_dl_bm, words * 8); if (!nb) return 0; g_dl_bm = nb; g_dl_cap = words; }
    memset(g_dl_bm, 0, words * 8);
    struct kvm_dirty_log dl = { .slot = w->slot, .dirty_bitmap = g_dl_bm };
    if (ioctl(g_vm_fd, KVM_GET_DIRTY_LOG, &dl) < 0) return 0;
    g_dl_harvests++;
    UINT64 n = 0;
    for (UINT64 i = 0; i < words; i++)
        for (UINT64 b = g_dl_bm[i]; b; b &= b - 1) {
            UINT64 idx = i * 64 + (UINT64)__builtin_ctzll(b);
            INT64 off = (INT64)((UINT8 *)w->hva - guest_mem_base) + (INT64)(idx * KVM_PAGE_SIZE);
            if (g_hma_h && (UINT8 *)w->hva >= g_hma_h && (UINT8 *)w->hva < g_hma_h + 0x10000)   /* §a20-alias — H 는 지금 가리키는 곳 */
                off = (INT64)(g_hma_tgt - guest_mem_base) + (INT64)((UINT8 *)w->hva - g_hma_h) + (INT64)(idx * KVM_PAGE_SIZE);
            /* ★§dl-backing (11-27) — 게스트 RAM 바깥에 백킹된 페이지 (칩셋 섀도 DRAM · ROM BAR · VRAM 뱅크 · 높은 페이지) 는
             *   RAM 오프셋이 없다 — 매핑된 GPA 로 알린다.  예전엔 버렸다: HV 가 섀도 BIOS 에 쓴 것이 JIT 코드 캐시에 안 닿았다. */
            if (off >= 0 && (UINT64)off < g_managed_pages * KVM_PAGE_SIZE) dl_page((UINT64)off / KVM_PAGE_SIZE, cb, arg);
            else dl_page((w->gpa + idx * KVM_PAGE_SIZE) / KVM_PAGE_SIZE, cb, arg);
            n++;
        }
    g_dl_pages_total += n;
    return n;
}
BOOLEAN kvm_backend_dirty_log_on(void) { return g_dirty_log; }
/* ★§dl-stage (11-30) — read the slots' dirty bitmaps HERE, outside the ring-0 VM (run.c jit_step, just before the JIT window),
 *   into the pending set collect hands out — only when the guest ran on KVM since.  collect runs at the JIT's entry, inside
 *   the runtime VM, where every syscall is forwarded: an empty ioctl costs 10–12 µs there against ~1 µs here, and the
 *   six RAM slots' KVM_GET_DIRTY_LOG were ~90 µs of each HV → JIT switch (DESIGN-HYBRID §5.18).  WHPX does the same
 *   (host/win/whpx.c — a WHPX call from inside does not come back at all). */
static volatile BOOLEAN g_dl_ran;        /* KVM_RUN since the last stage/collect */
void    kvm_backend_dirty_stage(void)
{
    if (!g_dirty_log || !g_dl_ran) return;
    g_dl_ran = FALSE;
    for (UINT32 h = 0; h < g_have_n; h++) (void)dl_harvest(&g_have[h], NULL, NULL);
}
/* 지난번 이 함수 뒤로 HV 가 쓴 게스트 RAM 페이지마다 cb (지운 슬롯에서 거둔 것 포함).  반환 = 더러운 페이지 수 (중복 가능). */
UINT64 kvm_backend_dirty_collect(void (*cb)(UINT64 gpa, void *arg), void *arg)
{
    if (!g_dirty_log) return 0;
    UINT64 n = 0;
    if (g_dl_pend)
        for (UINT64 i = 0; i < (g_dl_pend_pages + 63) / 64; i++)
            for (UINT64 b = g_dl_pend[i]; b; b &= b - 1) { cb((i * 64 + (UINT64)__builtin_ctzll(b)) * KVM_PAGE_SIZE, arg); n++; }
    if (g_dl_pend) memset(g_dl_pend, 0, (g_dl_pend_pages + 63) / 64 * 8);
    for (UINT32 i = 0; i < g_dl_hi_n; i++) { cb(g_dl_hi[i] * KVM_PAGE_SIZE, arg); n++; }   /* §dl-backing */
    g_dl_hi_n = 0;
    if (g_dl_ran) {   /* the guest ran on KVM after the stage (or none came) — read the slots here (forwarded, but correct) */
        g_dl_ran = FALSE;
        for (UINT32 h = 0; h < g_have_n; h++) n += dl_harvest(&g_have[h], cb, arg);
    }
    return n;
}

static void kvm_slot_delete(const kvm_slotwant_t *w)
{
    if (g_dirty_log) (void)dl_harvest(w, NULL, NULL);   /* §hyb-dirty — 지우면 비트가 사라진다 */
    struct kvm_userspace_memory_region del = { .slot = w->slot };
    if (!w->smram) ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, &del);
    if (w->smram || kvm_slot_has_as1(w)) {
        del.slot = w->slot | KVM_SMM_ADDR_SPACE;
        ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, &del);
    }
}

/* §a20-hma — the A20 gate on the HV axis (DESIGN-A20 D4).  KVM has no A20 facility,
 * so the gate is made real where it matters: the HMA window [1 MB, 1 MB + 64 KB) is
 * always its own slot, and while the gate is CLOSED that slot is backed by the
 * host pages of [0, 64 KB) — FFFF:0010.. wraps to 0000:0000.. as on the bus.  A
 * toggle therefore re-creates one 64 KB slot (the rebuild is a diff), applied
 * lazily before the next entry, so an open/close pair between two entries costs
 * nothing.  Measured on real Award + Win98: 2108 gate changes per boot, 2048 of
 * them in HIMEM's init burst — not the «tens of thousands» D4 ⓐ assumed.
 * Only bit 20 inside the HMA is modelled (odd megabytes above stay unmasked —
 * real-mode code cannot reach them).  The SMM address space mirrors the same
 * slot (on hardware A20M# is ignored in SMM; no handler of ours touches the HMA). */
#define KVM_HMA_LO_PG (0x100000u / KVM_PAGE_SIZE)
#define KVM_HMA_HI_PG (0x110000u / KVM_PAGE_SIZE)
static UINT32 g_kvm_a20_slots = A20_MASK_OPEN;    /* g_a20_mask the slots were built for */
UINT64 g_kvm_a20_rebuilds;                        /* gate changes that reached the slots */

static inline const kvm_page_t *kvm_page_eff(UINT64 pn, BOOLEAN a20_off)
{
    if (a20_off && pn >= KVM_HMA_LO_PG && pn < KVM_HMA_HI_PG)
        return &g_pagemap[pn - KVM_HMA_LO_PG];
    return &g_pagemap[pn];
}

/* §a20-alias — 이 페이지를 슬롯에 넣을 때 쓸 호스트 주소.  HMA 의 «그 자리 RAM» 은 별칭 창 H 로. */
static BOOLEAN hma_alias_ok(void)
{
    if (!g_hma_h) return FALSE;
    for (UINT64 k = 0; k < 16; k++) {
        const kvm_page_t *a = &g_pagemap[KVM_HMA_LO_PG + k], *b = &g_pagemap[k];
        if (a->kind != PG_RAM || a->hva != guest_mem_base + (KVM_HMA_LO_PG + k) * KVM_PAGE_SIZE) return FALSE;
        if (b->kind != PG_RAM || b->hva != guest_mem_base + k * KVM_PAGE_SIZE) return FALSE;
    }
    return TRUE;
}
static inline void *slot_hva(UINT64 pn, BOOLEAN a20_off, BOOLEAN alias)
{
    if (alias && pn >= KVM_HMA_LO_PG && pn < KVM_HMA_HI_PG) return g_hma_h + (pn - KVM_HMA_LO_PG) * KVM_PAGE_SIZE;
    return kvm_page_eff(pn, a20_off)->hva;
}
/* ★§a20-fast (2026-11-22) — 게이트만 움직였으면 (다른 변경이 밀려 있지 않으면) HMA 범위의 슬롯만 바꾼다.  전체 다시 짜기는
 *   RAM 페이지를 한 바퀴 돌고 높은 별칭을 O(n²) 정렬한 뒤 diff 한다 — msdoskr 부팅의 HIMEM 이 1 초에 수천 번 토글하는 구간
 *   (~10 초) 에서 토글 한 번이 140–250 µs 였다.  HMA 는 원래 제 슬롯이라 (아래 run 이 그 경계에서 끊긴다) 그 범위만으로 닫힌다. */
static void kvm_emit_slot(UINT32 slot, UINT32 flags, UINT64 gpa, UINT64 size, void *hva);
static void kvm_slot_delete(const kvm_slotwant_t *w);
static BOOLEAN kvm_a20_fast(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("HV_A20_FAST"); on = !(e && e[0] == '0'); }
    if (!on || g_slots_dirty || KVM_HMA_HI_PG > g_managed_pages) return FALSE;
    const BOOLEAN a20_off = (g_a20_mask != A20_MASK_OPEN);
    const UINT64 lo = (UINT64)KVM_HMA_LO_PG * KVM_PAGE_SIZE, hi = (UINT64)KVM_HMA_HI_PG * KVM_PAGE_SIZE;
    const BOOLEAN alias = hma_alias_ok();
    /* §a20-alias — 슬롯이 이미 H 를 가리키면 끼우기만 */
    if (alias) {
        BOOLEAN have_alias = FALSE;
        for (UINT32 h = 0; h < g_have_n; h++)
            if (!g_have[h].smram && g_have[h].gpa == lo && g_have[h].size == hi - lo && (UINT8 *)g_have[h].hva == g_hma_h) have_alias = TRUE;
        if (have_alias) {
            if (g_dirty_log)                     /* 옛 대상의 더티 비트부터 — 끼운 뒤엔 다른 페이지로 읽힌다 */
                for (UINT32 h = 0; h < g_have_n; h++)
                    if ((UINT8 *)g_have[h].hva == g_hma_h) (void)dl_harvest(&g_have[h], NULL, NULL);
            if (hma_retarget(a20_off)) { g_kvm_a20_slots = g_a20_mask; g_kvm_a20_rebuilds++; return TRUE; }
        }
        if (!hma_retarget(a20_off)) return FALSE;
    }
    kvm_slotwant_t nw[16]; UINT32 n = 0;
    for (UINT64 i = KVM_HMA_LO_PG; i < KVM_HMA_HI_PG; ) {
        const kvm_page_t *pg = kvm_page_eff(i, a20_off);
        if (pg->kind == PG_TRAP || pg->hva == NULL) { i++; continue; }
        UINT64 j = i + 1;
        while (j < KVM_HMA_HI_PG && kvm_page_eff(j, a20_off)->kind == pg->kind
               && slot_hva(j, a20_off, alias) == (void *)((UINT8 *)slot_hva(j - 1, a20_off, alias) + KVM_PAGE_SIZE))
            j++;
        if (n >= 16) return FALSE;
        UINT32 flags = 0;
        if (pg->kind == PG_RO) flags |= KVM_MEM_READONLY;
        else if (g_dirty_log)  flags |= KVM_MEM_LOG_DIRTY_PAGES;
        nw[n++] = (kvm_slotwant_t){ .gpa = i * KVM_PAGE_SIZE, .size = (j - i) * KVM_PAGE_SIZE, .hva = slot_hva(i, a20_off, alias),
                                    .flags = flags, .kind = pg->kind, .smram = 0, .slot = ~0u };
        i = j;
    }
    /* 옛 HMA 슬롯 지우기 (HMA 범위 «안» 에만 있다 — 걸친 슬롯이 있으면 전체 길로) */
    for (UINT32 h = 0; h < g_have_n; h++) {
        const kvm_slotwant_t *w = &g_have[h];
        if (w->smram) continue;
        BOOLEAN in = w->gpa >= lo && w->gpa + w->size <= hi, ov = w->gpa < hi && w->gpa + w->size > lo;
        if (ov && !in) return FALSE;
    }
    if (g_have_n + n > KVM_MAX_DYN_SLOTS) return FALSE;
    static UINT8 used[KVM_REGION_SLOT];
    memset(used, 0, sizeof used);
    UINT32 k = 0;
    for (UINT32 h = 0; h < g_have_n; h++) {
        const kvm_slotwant_t *w = &g_have[h];
        if (!w->smram && w->gpa >= lo && w->gpa + w->size <= hi) { kvm_slot_delete(w); continue; }
        used[w->slot] = 1;
        g_have[k++] = *w;
    }
    UINT32 next = 0;
    for (UINT32 m = 0; m < n; m++) {
        while (next < KVM_REGION_SLOT && used[next]) next++;
        if (next >= KVM_REGION_SLOT) { g_have_n = k; g_slots_dirty = TRUE; return TRUE; }   /* 번호가 모자라다 — 다음 진입에 전체 길 */
        nw[m].slot = next; used[next] = 1;
        kvm_emit_slot(next, nw[m].flags, nw[m].gpa, nw[m].size, nw[m].hva);
        g_have[k++] = nw[m];
    }
    g_have_n = k;
    g_slotdesc_n = 0;
    for (UINT32 m = 0; m < g_have_n; m++)
        if (!g_have[m].smram && g_slotdesc_n < sizeof g_slotdesc / sizeof g_slotdesc[0])
            g_slotdesc[g_slotdesc_n++] = (kvm_slotdesc_t){ .gpa = g_have[m].gpa, .npages = g_have[m].size / KVM_PAGE_SIZE,
                                                           .slot = g_have[m].slot, .kind = g_have[m].kind };
    g_kvm_a20_slots = g_a20_mask; g_kvm_a20_rebuilds++;
    return TRUE;
}
/* Entry-side check: the gate moved since the slots were built → rebuild (diff). */
static inline void kvm_a20_sync(void)
{
    if (g_a20_mask != g_kvm_a20_slots) {
        UINT64 t0_ = g_hyb_meter ? tsc_rdtsc() : 0;
        BOOLEAN ok_ = kvm_a20_fast();
        if (t0_ && ok_) hyb_meter_note_slots(tsc_rdtsc() - t0_);
        if (!ok_) g_slots_dirty = TRUE;
    }
}

static void kvm_rebuild_slots(void)
{
    static kvm_slotwant_t want[KVM_MAX_DYN_SLOTS];
    UINT32 nw = 0;
#define WANT(g_, sz_, hva_, fl_, kind_, smram_) do {                                   \
        if (nw < KVM_MAX_DYN_SLOTS)                                                    \
            want[nw++] = (kvm_slotwant_t){ .gpa = (g_), .size = (sz_), .hva = (hva_),   \
                .flags = (fl_), .kind = (kind_), .smram = (smram_), .slot = ~0u };      \
        else fprintf(stderr, "[KVM] ★more than %u memslots wanted — the rest are "    \
                             "dropped\n", KVM_MAX_DYN_SLOTS);                          \
    } while (0)

    const BOOLEAN a20_off = (g_a20_mask != A20_MASK_OPEN);
    if (g_kvm_a20_slots != g_a20_mask) { g_kvm_a20_slots = g_a20_mask; g_kvm_a20_rebuilds++; }
    BOOLEAN alias = hma_alias_ok();                       /* §a20-alias */
    if (alias && !hma_retarget(a20_off)) alias = FALSE;
    UINT64 i = 0;
    while (i < g_managed_pages) {
        const kvm_page_t *pg = kvm_page_eff(i, a20_off);
        if (pg->kind == PG_TRAP || pg->hva == NULL) { i++; continue; }

        /* Extend the run while kind matches and host backing stays contiguous —
         * but never ACROSS a legacy-SMRAM-window edge.
         *
         * kvm_emit_slot skips the AS1 mirror of any slot that overlaps
         * 0xA0000-0xBFFFF, because kvm_emit_smram_slot owns that window in AS1 and
         * KVM rejects two overlapping slots in one address space.  That guard is
         * only correct if no slot STRADDLES an edge: when the aperture is directly
         * mapped (nothing traps there) low RAM coalesces into ONE run spanning
         * 0x00000..end, the guard then drops the whole thing, and AS1 is left with
         * no backing anywhere below 1 MB.  KVM's enter_smm() writes the 512-byte
         * save state to SMBASE+0xFE00 in AS1, so with SMBASE at the architectural
         * default 0x30000 that write lands at 0x3FE00 — in the hole — and the
         * failure path is kvm_vm_dead(): every later ioctl returns -EIO, silently.
         * Measured on the FreeDOS/SeaBIOS axis, at the FIRST SMI (APM cmd=0x00),
         * where SMBASE is still 0x30000 and the aperture is not yet trapped.
         * (5fe16800 fixed the same death on the Award axis, where the VBIOS had
         * already trapped the aperture — which happens to split the run, so the
         * neighbours mirrored fine and the whole-slot skip never showed.)
         *
         * Breaking the run at both edges makes the guard exact: every slot then
         * lies wholly inside or wholly outside the window. */
        const UINT64 SMRAM_LO_PG = 0xA0000 / KVM_PAGE_SIZE;
        const UINT64 SMRAM_HI_PG = 0xC0000 / KVM_PAGE_SIZE;
        UINT64 stop = g_managed_pages;
        if (i <  SMRAM_LO_PG) stop = SMRAM_LO_PG;
        else if (i < SMRAM_HI_PG) stop = SMRAM_HI_PG;
        /* §a20-hma — the HMA is a slot of its own whatever the gate, so a toggle
         * re-creates only it and never the RAM slots around it. */
        if (i < KVM_HMA_LO_PG) { if (stop > KVM_HMA_LO_PG) stop = KVM_HMA_LO_PG; }
        else if (i < KVM_HMA_HI_PG) { if (stop > KVM_HMA_HI_PG) stop = KVM_HMA_HI_PG; }

        UINT64 j = i + 1;
        while (j < stop
               && kvm_page_eff(j, a20_off)->kind == pg->kind
               && slot_hva(j, a20_off, alias) ==
                  (void *)((UINT8 *)slot_hva(j - 1, a20_off, alias) + KVM_PAGE_SIZE))
            j++;

        UINT32 flags = 0;
        if (pg->kind == PG_RO) flags |= KVM_MEM_READONLY;
        else if (g_dirty_log)  flags |= KVM_MEM_LOG_DIRTY_PAGES;  /* RAM only */
        WANT(i * KVM_PAGE_SIZE, (j - i) * KVM_PAGE_SIZE, slot_hva(i, a20_off, alias), flags, pg->kind, 0);
        i = j;
    }

    /* Above-window pages (high alias): sort by gpa, then coalesce contiguous
     * same-kind/contiguous-backing runs into slots, same as the RAM window. */
    for (UINT32 a = 0; a + 1 < g_himap_n; a++)
        for (UINT32 b = a + 1; b < g_himap_n; b++)
            if (g_himap[b].gpa < g_himap[a].gpa) {
                kvm_hipage_t t = g_himap[a]; g_himap[a] = g_himap[b]; g_himap[b] = t;
            }
    UINT32 hi = 0;
    while (hi < g_himap_n) {
        kvm_hipage_t *he = &g_himap[hi];
        if (he->kind == PG_TRAP || he->hva == NULL) { hi++; continue; }

        UINT32 hj = hi + 1;
        while (hj < g_himap_n
               && g_himap[hj].gpa == g_himap[hj - 1].gpa + KVM_PAGE_SIZE
               && g_himap[hj].kind == he->kind
               && g_himap[hj].hva == (void *)((UINT8 *)g_himap[hj - 1].hva + KVM_PAGE_SIZE))
            hj++;

        UINT32 flags = 0;
        if (he->kind == PG_RO) flags |= KVM_MEM_READONLY;
        else if (g_dirty_log)  flags |= KVM_MEM_LOG_DIRTY_PAGES;
        WANT(he->gpa, (UINT64)(hj - hi) * KVM_PAGE_SIZE, he->hva, flags, he->kind, 0);
        hi = hj;
    }

    /* One AS1-only slot for the legacy SMRAM window (see kvm_emit_smram_slot). */
    if (g_smm_as && guest_mem_base)
        WANT(0xA0000, 0x20000, guest_mem_base + 0xA0000, 0, PG_RAM, 1);
#undef WANT

    /* Keep what is already there; delete what is not wanted any more. */
    static UINT8 used[KVM_REGION_SLOT];
    memset(used, 0, sizeof used);
    for (UINT32 h = 0; h < g_have_n; h++) {
        UINT32 m = 0;
        for (; m < nw; m++)
            if (want[m].slot == ~0u && kvm_slot_same(&want[m], &g_have[h])) break;
        if (m < nw) { want[m].slot = g_have[h].slot; used[g_have[h].slot] = 1; }
        else kvm_slot_delete(&g_have[h]);
    }
    /* Emit the new ones on free numbers. */
    UINT32 next = 0;
    for (UINT32 m = 0; m < nw; m++) {
        if (want[m].slot == ~0u) {
            while (next < KVM_REGION_SLOT && used[next]) next++;
            if (next >= KVM_REGION_SLOT) { fprintf(stderr, "[KVM] ★out of memslot numbers\n"); break; }
            want[m].slot = next; used[next] = 1;
            if (want[m].smram) kvm_emit_smram_slot(next);
            else kvm_emit_slot(next, want[m].flags, want[m].gpa, want[m].size, want[m].hva);
        }
    }

    g_have_n = nw;
    memcpy(g_have, want, nw * sizeof want[0]);
    g_slotdesc_n = 0;
    for (UINT32 m = 0; m < nw; m++)
        if (!want[m].smram && g_slotdesc_n < sizeof g_slotdesc / sizeof g_slotdesc[0])
            g_slotdesc[g_slotdesc_n++] = (kvm_slotdesc_t){
                .gpa = want[m].gpa, .npages = want[m].size / KVM_PAGE_SIZE,
                .slot = want[m].slot, .kind = want[m].kind };
    g_slots_dirty = FALSE;
    if (g_cm_pio) kvm_cm_seqgc_update();   /* §hv-coalesce */
}

/* The kernel has declared this VM dead.
 *
 * KVM answers EVERY vm/vcpu ioctl with -EIO once it has hit a KVM_BUG_ON
 * (kvm->vm_bugged) — KVM_RUN, KVM_GET_REGS and KVM_GET_SREGS alike.  Nothing we
 * do afterwards can succeed, so the only useful behaviour is to say so once and
 * stop.  We used to perror() each failure and keep going, which turned one
 * unrecoverable event into an endless
 *     KVM_GET_REGS: Input/output error
 *     KVM_GET_SREGS: Input/output error
 *     KVM_RUN: Input/output error
 * scroll that also buried the kernel's own line explaining WHY — the one piece
 * of evidence that matters. */
static BOOLEAN g_kvm_dead;

static void kvm_note_dead(const char *what)
{
    if (g_kvm_dead) return;                 /* first report only */
    g_kvm_dead = TRUE;
    fprintf(stderr, "[KVM] %s failed: %s — the kernel is refusing every ioctl "
                    "(EIO == KVM_BUG_ON / vm_bugged).  Look for the `kvm:` line "
                    "just ABOVE this one; it is the only account of the cause.\n",
            what, strerror(errno));
}

/* ---- cache sync helpers ---------------------------------------------------*/
/* §sync-regs 노브 (kvm_backend_init 에서 정한다) — 끄면 예전 그대로 (대조축). */
static BOOLEAN g_sync_regs;          /* HV_SYNC_REGS=0 이면 끔 */
static BOOLEAN g_sync_verify;        /* HV_SYNC_VERIFY=1 — 사본을 ioctl 결과와 매번 대조 (검증 판 전용) */
static UINT64  g_sync_verify_bad;
static BOOLEAN g_gdbg_cache;         /* §gdbg-cache — HV_GDBG_CACHE=0 이면 끔 */
static BOOLEAN g_iostr_page;         /* §iostr-page — HV_IOSTR_PAGE=0 이면 끔 */
static BOOLEAN g_sync_push;          /* §sync-push — HV_SYNC_PUSH=0 이면 끔 */
static BOOLEAN g_iostr_walk;         /* §iostr-walk — HV_IOSTR_WALK=0 이면 끔 */

/* 디버그 레지스터를 «지금» 커널에서 가져온다 (dbg_stale 일 때만).  그 사이 pub->dr[] 에 누가 써 넣었으면 그 값이 새것이다. */
static void kvm_dbg_fresh(kvm_vcpu_t *k)
{
    if (!k->dbg_stale || g_kvm_dead) return;
    k->dbg_stale = FALSE;
    if (ioctl(k->vcpufd, KVM_GET_DEBUGREGS, &k->dbg) < 0) { kvm_note_dead("KVM_GET_DEBUGREGS"); return; }
    for (int i = 0; i < 4; i++) {
        if (k->pub->dr[i] != k->dr_seen[i]) { k->dbg.db[i] = k->pub->dr[i]; k->dbg_dirty = TRUE; }
        else k->pub->dr[i] = k->dbg.db[i];                        /* HV 가 쓴 DR0-3 → 그림자 */
        k->dr_seen[i] = k->pub->dr[i];
    }
}

/* §sregs-lazy (12-11 · BENCH-COMPARISON §exit-cost) — exit 마다 커널이 sregs (세그먼트 8 개 · 표 · CR · EFER) 를 run 페이지에
 *   싣는 일이 XP 의 포트 exit 한 번에 ≈0.45 µs (perf · QEMU 대비 차이 1.2 µs 의 큰 몫).  대부분의 exit (포트 · MMIO) 는 sregs 를
 *   안 본다 — 그래서 kvm_valid_regs 를 REGS 만으로 두고, sregs 는 누가 «읽거나 쓸 때» (SR) GET_SREGS ioctl 로 가져온다.
 *   `HV_SREGS_LAZY=0` = 예전 (늘 싣기).  g_sregs_fetch = 가져온 횟수 (KSTAT 줄). */
static BOOLEAN g_sregs_lazy;
static UINT64  g_sregs_fetch;
static void kvm_sregs_fresh(kvm_vcpu_t *k)
{
    if (!k->sregs_stale) return;
    k->sregs_stale = FALSE;
    g_sregs_fetch++;
    if (!g_kvm_dead && ioctl(k->vcpufd, KVM_GET_SREGS, &k->sregs_) < 0) kvm_note_dead("KVM_GET_SREGS");
}
static inline struct kvm_sregs *kvm_sregs(kvm_vcpu_t *k) { kvm_sregs_fresh(k); return &k->sregs_; }
#define SR(k) (*kvm_sregs(k))

static void kvm_pull_regs(kvm_vcpu_t *k)
{
    if (g_kvm_dead) return;
    if (k->sync_ok) {
        /* §sync-regs — 커널이 KVM_RUN 끝에서 채운 사본 */
        k->regs  = k->run->s.regs.regs;
        if (g_sregs_lazy) {
            /* §sregs-lazy — sregs 는 커널이 안 실었다 (kvm_valid_regs = REGS 만) · 쓸 때 GET_SREGS */
            k->sregs_stale = TRUE;
            if (g_sync_verify) kvm_sregs_fresh(k);
        } else {
            k->sregs_ = k->run->s.regs.sregs;
            k->sregs_stale = FALSE;
        }
        /* ★interrupt_bitmap (주입해 두고 아직 배달 안 된 외부 인터럽트) — 사본은 KVM_RUN 끝 시점 것이라 뒤이은 GET_SREGS 와 어긋난다
         *   (검증 판: 사본엔 벡터 8 이 켜 있고 ioctl 은 0).  우리는 이 칸을 안 읽고, SET_SREGS 는 켜진 비트를 «다시 건다» —
         *   0 이면 걸린 주입을 그대로 둔다.  그러니 비워 두는 것이 안전하다 (이중 주입이 생길 수 없다). */
        if (!k->sregs_stale) memset(k->sregs_.interrupt_bitmap, 0, sizeof k->sregs_.interrupt_bitmap);
        if (g_sync_verify) {
            struct kvm_regs r; struct kvm_sregs s;
            static UINT64 ibm_n;
            if (ioctl(k->vcpufd, KVM_GET_REGS, &r) == 0 && ioctl(k->vcpufd, KVM_GET_SREGS, &s) == 0) {
                for (int q = 0; q < 4; q++) if (s.interrupt_bitmap[q]) { if (ibm_n++ < 4) serial_printf("[kvm] §sync-regs 검증: ioctl 의 interrupt_bitmap 켜짐 (사본은 비움)\n"); break; }
                memset(s.interrupt_bitmap, 0, sizeof s.interrupt_bitmap);
            } else memcpy(&r, &k->regs, sizeof r), memcpy(&s, &k->sregs_, sizeof s);
            if (memcmp(&r, &k->regs, sizeof r) || memcmp(&s, &k->sregs_, sizeof s)) {
                if (g_sync_verify_bad++ < 8) {
                    serial_printf("[kvm] §sync-regs 검증 어긋남 #%lu exit=%u rip %lx/%lx cr0 %lx/%lx", g_sync_verify_bad,
                                  (UINT64)k->run->exit_reason, k->regs.rip, r.rip, k->sregs_.cr0, s.cr0);
                    const UINT8 *a = (const UINT8 *)&k->regs, *b = (const UINT8 *)&r;
                    for (UINT32 o = 0; o < sizeof r; o++) if (a[o] != b[o]) serial_printf(" regs+%u:%x/%x", (UINT64)o, (UINT64)a[o], (UINT64)b[o]);
                    a = (const UINT8 *)&k->sregs_; b = (const UINT8 *)&s;
                    for (UINT32 o = 0; o < sizeof s; o++) if (a[o] != b[o]) serial_printf(" sregs+%u:%x/%x", (UINT64)o, (UINT64)a[o], (UINT64)b[o]);
                    serial_printf("\n");
                }
                k->regs = r; k->sregs_ = s;
            }
        }
        k->dbg_stale = TRUE;
        k->regs_dirty = k->sregs_dirty = FALSE;
        return;
    }
    if (k->run->kvm_dirty_regs & KVM_SYNC_X86_REGS) {   /* §sync-push 가 맡겨 둔 GPR — KVM_RUN 전에 읽으면 커널 값은 옛것이다 */
        if (ioctl(k->vcpufd, KVM_SET_REGS, &k->run->s.regs.regs) < 0) kvm_note_dead("KVM_SET_REGS");
        k->run->kvm_dirty_regs &= ~(UINT64)KVM_SYNC_X86_REGS;
    }
    if (ioctl(k->vcpufd, KVM_GET_REGS,  &k->regs)  < 0) kvm_note_dead("KVM_GET_REGS");
    if (ioctl(k->vcpufd, KVM_GET_SREGS, &k->sregs_) < 0) kvm_note_dead("KVM_GET_SREGS");
    k->sregs_stale = FALSE;
    if (ioctl(k->vcpufd, KVM_GET_DEBUGREGS, &k->dbg) < 0) kvm_note_dead("KVM_GET_DEBUGREGS");
    for (int i = 0; i < 4; i++) k->dr_seen[i] = k->pub->dr[i] = k->dbg.db[i];   /* HV 가 쓴 DR0-3 → 그림자 */
    k->dbg_stale = FALSE;
    k->regs_dirty = k->sregs_dirty = k->dbg_dirty = FALSE;
}
static BOOLEAN g_split;                      /* §split-irqchip (아래) */
static BOOLEAN g_split_avic_block = TRUE;    /* §split-avic — SPLIT_AVIC_BLOCK=0 이면 FALSE (kvm_split_setup) */
/* The IA32_APIC_BASE KVM must hold — see kvm_push_regs. */
static UINT64 kvm_model_apic_base(UINT64 cur)
{
    /* §split-irqchip — while lapic.c holds the local APIC the kernel's is hardware-disabled: its FEE00000 window then
     *   exits to us (the JIT engine's single-instruction HV steps touch OUR APIC, as before split). */
    if (lapic_present() && g_split && !apic_bus_kernel()) return lapic_base_msr() & ~0x800ull;
    return lapic_present() ? lapic_base_msr() : (cur & ~0x800ull);
}

static BOOLEAN kvm_gdbg_off(void);
/* §split-irqchip — KVM_SET_SREGS 는 cr8 로 커널 LAPIC 의 TPR 을 «늘» 쓴다 (TPR = cr8 << 4).  커널이 LAPIC 을 쥐면 캐시의 cr8 은
 *   낡았을 수 있다 (JIT 구간 · 주인 바뀜 뒤) — 밀기 전에 커널의 지금 값으로.  TPR 의 아래 4 비트는 그래도 잃는다 (전달 판정은 위
 *   4 비트만 쓴다).  KVM_SET_LAPIC 으로 되돌려 보았더니 XP HYBRID 가 로그온 뒤 게스트 시계가 멈췄다 (12-10 — 원인 미상 · 되돌림).  XP HYBRID 부팅 블루스크린 (IRQL_NOT_LESS_OR_EQUAL · 12-10) — §tlb-cross 가 TPR 을 f0 으로 덮었다. */
static void kvm_split_cr8(kvm_vcpu_t *k, struct kvm_sregs *s)
{
    if (!g_split || !apic_bus_kernel()) return;
    struct kvm_sregs cur;
    if (ioctl(k->vcpufd, KVM_GET_SREGS, &cur) == 0) s->cr8 = SR(k).cr8 = cur.cr8;
}
static void kvm_push_regs(kvm_vcpu_t *k)
{
    if (g_kvm_dead) return;
    /* ★§sync-push (2026-12-02) — GPR 만 바뀌었고 (IN 의 RAX 등 · exit 대부분) 게스트 디버그가 꺼져 있으면 SET_REGS ioctl 대신
     *   run 페이지 사본에 써 두고 kvm_dirty_regs 로 알린다 — 커널이 다음 KVM_RUN 첫머리 (sync_regs) 에서 SET_REGS 와 같은
     *   __set_regs 로 싣는다.  exit 당 ioctl 하나 (≈0.8 µs) 와, 그것이 무력화하던 §gdbg-cache (SET_GUEST_DEBUG ≈0.45 µs) 를 던다.
     *   디버그가 켜져 있으면 예전 길 — SET_REGS 가 RFLAGS 를 다시 써서 그 뒤 SET_GUEST_DEBUG 로 다시 무장해야 하는데, 사본은
     *   KVM_RUN 안에서 «무장 뒤» 에 실린다.  sregs 가 같이 바뀐 push (엔진 핸드오프 · 모드 전환) 도 예전 길.  `HV_SYNC_PUSH=0` = 예전 길. */
    if (k->regs_dirty && !k->sregs_dirty && g_sync_push && kvm_gdbg_off()) {
        k->run->s.regs.regs = k->regs;
        k->run->kvm_dirty_regs |= KVM_SYNC_X86_REGS;
        k->sync_ok = FALSE;
        k->regs_dirty = FALSE;
    }
    if (k->regs_dirty || k->sregs_dirty) k->sync_ok = FALSE, k->state_pushed = TRUE;
    if (k->regs_dirty) k->run->kvm_dirty_regs &= ~(UINT64)KVM_SYNC_X86_REGS;   /* §sync-push — 캐시가 맡겨 둔 것보다 새것이다 */
    if (k->regs_dirty  && ioctl(k->vcpufd, KVM_SET_REGS,  &k->regs)  < 0) kvm_note_dead("KVM_SET_REGS");
    if (k->sregs_dirty) {
        kvm_sregs_fresh(k);              /* §sregs-lazy — 표시만 하고 안 가져온 자리 (kvm_mark_sregs 류) */
        /* struct kvm_sregs carries apic_base, and KVM derives the runtime CPUID.APIC bit from its enable
         * (bit 11).  Its cached copy holds the reset default (enable set) that KVM_GET_SREGS never
         * re-clears, so every push states the base OUR model has: a machine without a local APIC keeps the
         * enable clear (otherwise a full push — notably the JIT->HV handoff — re-adds the CPUID bit and
         * SeaBIOS POST reads an unbacked LAPIC at FEE000F0), a machine with one (A2) hands KVM the guest's
         * IA32_APIC_BASE (msr_emu owns MSR 1Bh; KVM only needs the enable for CPUID). */
        SR(k).apic_base = kvm_model_apic_base(SR(k).apic_base);
        kvm_split_cr8(k, &SR(k));
        lapic_irqlog('P', 0, 0);
        if (ioctl(k->vcpufd, KVM_SET_SREGS, &SR(k)) < 0) kvm_note_dead("KVM_SET_SREGS");

    }
    /* 그림자(DR0-3)가 바뀌었으면 같이 민다.  dbg 를 아직 안 가져왔으면 (§sync-regs) 그림자에 누가 써 넣었을 때만 가져와 비교한다 —
     *   아무도 안 썼으면 그림자도 dbg 도 «그 KVM_RUN 전» 값 그대로라 밀 것이 없다. */
    BOOLEAN wrote = FALSE;
    for (int i = 0; i < 4; i++) if (k->pub->dr[i] != k->dr_seen[i]) wrote = TRUE;
    if (wrote) kvm_dbg_fresh(k);
    if (!k->dbg_stale)
        for (int i = 0; i < 4; i++)
            if (k->pub->dr[i] != k->dbg.db[i]) { k->dbg.db[i] = k->pub->dr[i]; k->dbg_dirty = TRUE; }
    if (k->dbg_dirty) {
        k->state_pushed = TRUE;
        if (ioctl(k->vcpufd, KVM_SET_DEBUGREGS, &k->dbg) < 0) kvm_note_dead("KVM_SET_DEBUGREGS");
    }
    for (int i = 0; i < 4; i++) k->dr_seen[i] = k->pub->dr[i];
    k->regs_dirty = k->sregs_dirty = k->dbg_dirty = FALSE;
}

/* vm_ops.sync_dr — 다른 엔진 (JIT 창 · 스냅샷) 이 `vcpu_t.dr[]` 그림자를 읽기 «전» 에. */
static void kvm_sync_dr(vcpu_t *v) { kvm_dbg_fresh(KV(v)); }

/* ================================================================== */
/* Segment attribute (VMCB-compressed) <-> struct kvm_segment          */
/*                                                                     */
/* VMCB 12-bit attrib:  [3:0]=Type [4]=S [6:5]=DPL [7]=P               */
/*                       [8]=AVL [9]=L [10]=D/B [11]=G                 */
/* This is exactly the HWST exchange encoding (seg_db_bit = 10).       */
/* ================================================================== */

static UINT16 kseg_to_attrib(const struct kvm_segment *s)
{
    if (s->unusable) return 0;        /* null/unusable -> P=0, all clear */
    return (UINT16)((s->type & 0xF)
                  | ((s->s     & 1) << 4)
                  | ((s->dpl   & 3) << 5)
                  | ((s->present& 1) << 7)
                  | ((s->avl   & 1) << 8)
                  | ((s->l     & 1) << 9)
                  | ((s->db    & 1) << 10)
                  | ((s->g     & 1) << 11));
}
static void attrib_to_kseg(UINT16 a, struct kvm_segment *s)
{
    s->type    = a & 0xF;
    s->s       = (a >> 4)  & 1;
    s->dpl     = (a >> 5)  & 3;
    s->present = (a >> 7)  & 1;
    s->avl     = (a >> 8)  & 1;
    s->l       = (a >> 9)  & 1;
    s->db      = (a >> 10) & 1;
    s->g       = (a >> 11) & 1;
    s->unusable = s->present ? 0 : 1;
}

/* Map a VM_SEG_* index to the struct kvm_sregs member. */
static struct kvm_segment *ksreg_seg(kvm_vcpu_t *k, int which)
{
    switch (which) {
    case VM_SEG_ES: return &SR(k).es;
    case VM_SEG_CS: return &SR(k).cs;
    case VM_SEG_SS: return &SR(k).ss;
    case VM_SEG_DS: return &SR(k).ds;
    case VM_SEG_FS: return &SR(k).fs;
    case VM_SEG_GS: return &SR(k).gs;
    case VM_SEG_LDTR: return &SR(k).ldt;
    case VM_SEG_TR:   return &SR(k).tr;
    default: return NULL;     /* GDTR/IDTR are kvm_dtable, handled separately */
    }
}

/* ================================================================== */
/* Register accessors (operate on the cache)                           */
/* ================================================================== */

static UINT64 kvm_get_rax(vcpu_t *v)            { return KV(v)->regs.rax; }
static void   kvm_set_rax(vcpu_t *v, UINT64 x)  { KV(v)->regs.rax = x; KV(v)->regs_dirty = TRUE; }
static UINT64 kvm_get_rsp(vcpu_t *v)            { return KV(v)->regs.rsp; }
static void   kvm_set_rsp(vcpu_t *v, UINT64 x)  { KV(v)->regs.rsp = x; KV(v)->regs_dirty = TRUE; }
static UINT64 kvm_get_rip(vcpu_t *v)            { return KV(v)->regs.rip; }
static void   kvm_set_rip(vcpu_t *v, UINT64 x)  { KV(v)->regs.rip = x; KV(v)->regs_dirty = TRUE; }
static UINT64 kvm_get_rflags(vcpu_t *v)           { return KV(v)->regs.rflags; }
static void   kvm_set_rflags(vcpu_t *v, UINT64 x) { KV(v)->regs.rflags = x; KV(v)->regs_dirty = TRUE; }

/* All GPRs live in kvm_regs (unlike svm/vmx where RBX..RBP sit in vcpu->gprs).
 * Index per VM_GPR_* (RBX,RCX,RDX,RSI,RDI,RBP). */
static UINT64 kvm_get_gpr(vcpu_t *v, int idx)
{
    struct kvm_regs *r = &KV(v)->regs;
    switch (idx) {
    case VM_GPR_RBX: return r->rbx;
    case VM_GPR_RCX: return r->rcx;
    case VM_GPR_RDX: return r->rdx;
    case VM_GPR_RSI: return r->rsi;
    case VM_GPR_RDI: return r->rdi;
    case VM_GPR_RBP: return r->rbp;
    default: return 0;
    }
}
static void kvm_set_gpr(vcpu_t *v, int idx, UINT64 x)
{
    struct kvm_regs *r = &KV(v)->regs;
    switch (idx) {
    case VM_GPR_RBX: r->rbx = x; break;
    case VM_GPR_RCX: r->rcx = x; break;
    case VM_GPR_RDX: r->rdx = x; break;
    case VM_GPR_RSI: r->rsi = x; break;
    case VM_GPR_RDI: r->rdi = x; break;
    case VM_GPR_RBP: r->rbp = x; break;
    default: return;
    }
    KV(v)->regs_dirty = TRUE;
}

static UINT64 kvm_get_cr0(vcpu_t *v)           { return SR(KV(v)).cr0; }
static void   kvm_set_cr0(vcpu_t *v, UINT64 x) { SR(KV(v)).cr0 = x; KV(v)->sregs_dirty = TRUE; }
static UINT64 kvm_get_cr3(vcpu_t *v)           { return SR(KV(v)).cr3; }
static void   kvm_set_cr3(vcpu_t *v, UINT64 x) { SR(KV(v)).cr3 = x; KV(v)->sregs_dirty = TRUE; }
static UINT64 kvm_get_cr4(vcpu_t *v)           { return SR(KV(v)).cr4; }
static void   kvm_set_cr4(vcpu_t *v, UINT64 x) { SR(KV(v)).cr4 = x; KV(v)->sregs_dirty = TRUE; }
static UINT64 kvm_get_cr2(vcpu_t *v)           { return SR(KV(v)).cr2; }
static void   kvm_set_cr2(vcpu_t *v, UINT64 x) { SR(KV(v)).cr2 = x; KV(v)->sregs_dirty = TRUE; }
static UINT64 kvm_get_fault_addr(vcpu_t *v)    { return SR(KV(v)).cr2; }

static vm_seg_t kvm_get_seg(vcpu_t *v, int which)
{
    kvm_vcpu_t *k = KV(v);
    vm_seg_t out = {0};
    if (which == VM_SEG_GDTR || which == VM_SEG_IDTR) {
        struct kvm_dtable *d = (which == VM_SEG_GDTR) ? &SR(k).gdt : &SR(k).idt;
        out.base = d->base; out.limit = d->limit; out.selector = 0; out.attrib = 0;
        return out;
    }
    struct kvm_segment *s = ksreg_seg(k, which);
    if (!s) return out;
    out.selector = s->selector;
    out.attrib   = kseg_to_attrib(s);
    out.limit    = s->limit;
    out.base     = s->base;
    return out;
}
static void kvm_set_seg(vcpu_t *v, int which, vm_seg_t seg)
{
    kvm_vcpu_t *k = KV(v);
    if (which == VM_SEG_GDTR || which == VM_SEG_IDTR) {
        struct kvm_dtable *d = (which == VM_SEG_GDTR) ? &SR(k).gdt : &SR(k).idt;
        d->base = seg.base; d->limit = (UINT16)seg.limit;
        k->sregs_dirty = TRUE;
        return;
    }
    struct kvm_segment *s = ksreg_seg(k, which);
    if (!s) return;
    s->selector = seg.selector;
    s->limit    = seg.limit;
    s->base     = seg.base;
    attrib_to_kseg(seg.attrib, s);
    k->sregs_dirty = TRUE;
}

/* CPL: KVM tracks it in sregs.cs.dpl-ish; the canonical source is sregs.ss.dpl
 * in protected mode, but KVM exposes the real CPL via cs.selector low bits in
 * real mode (0).  Our consumers want the architectural CPL — use ss.dpl which
 * KVM keeps coherent. */
static UINT8 kvm_get_cpl(vcpu_t *v)           { return SR(KV(v)).ss.dpl; }
static void  kvm_set_cpl(vcpu_t *v, UINT8 cpl)
{
    /* CPL is derived from segment DPLs; setting it directly is only meaningful
     * for the JIT peer.  Mirror onto cs/ss dpl so a subsequent KVM_RUN
     * (which validates sregs) stays consistent. */
    kvm_vcpu_t *k = KV(v);
    SR(k).cs.dpl = cpl & 3;
    SR(k).ss.dpl = cpl & 3;
    k->sregs_dirty = TRUE;
}

static UINT64 kvm_get_dr6(vcpu_t *v)           { kvm_dbg_fresh(KV(v)); return KV(v)->dbg.dr6; }
static void   kvm_set_dr6(vcpu_t *v, UINT64 x) { kvm_dbg_fresh(KV(v)); KV(v)->dbg.dr6 = x; KV(v)->dbg_dirty = TRUE; }
static UINT64 kvm_get_dr7(vcpu_t *v)           { kvm_dbg_fresh(KV(v)); return KV(v)->dbg.dr7; }
static void   kvm_set_dr7(vcpu_t *v, UINT64 x) { kvm_dbg_fresh(KV(v)); KV(v)->dbg.dr7 = x; KV(v)->dbg_dirty = TRUE; }

/* ================================================================== */
/* ★§split-irqchip (12-10 · 사용자 결정 — 대조 벤치 H1–H3)             */
/* ================================================================== */
/* LAPIC 이 있는 머신 (P4 · i845) 의 HV 엔진에서 로컬 APIC 을 KVM 커널 것으로 (split irqchip: LAPIC 만 커널 · PIC/PIT/IOAPIC 은 우리).
 *   XP 의 LAPIC 접근 (EOI · ICR · 타이머 · TPR) 이 사용자 공간 exit 이던 것이 커널 안에서 끝난다 (QEMU-KVM 기본 구성과 같은 몫).
 *   · 누가 쥐나 = apic_bus.c (apic_bus_kernel) — HV 엔진이 돌면 커널, JIT 엔진이면 우리 lapic.c.  바꿀 때 상태를 KVM_GET/SET_LAPIC 로 옮긴다
 *     (vcpu_cpu_set → apic_bus_set_kernel(FALSE) · kvm_vmrun 진입 → (TRUE)).  타이머 현재 값도 옮겨진다 (KVM 은 SET 의 TMCCT 에서 센다).
 *   · IOAPIC 의 메시지 → KVM_SIGNAL_MSI.  레벨 벡터의 EOI → KVM_EXIT_IOAPIC_EOI → ioapic_eoi (KVM 이 그 벡터를 알도록 GSI 경로를 IOAPIC 표와 맞춤).
 *   · 8259 → KVM_INTERRUPT (커널 LAPIC 이 LINT0 ExtINT 로 받을 때만 — run->ready_for_interrupt_injection).
 *   · HLT 는 커널 안에서 잔다 (KVM_EXIT_HLT 없음) — 깨움은 커널 LAPIC 의 IRR 이나 우리 타이머의 선점 신호.
 *   · §vapic: TPR 접근 보고 = KVM_TPR_ACCESS_REPORTING → KVM_EXIT_TPR_ACCESS · TPR 기록은 KVM_SET_VAPIC_ADDR (QEMU 의 커널 APIC 길).
 *   · 버스 클럭 = 우리 cpu_clock 버스 (KVM_CAP_X86_APIC_BUS_CYCLES_NS) — 두 엔진의 TMICT 가 같은 시간이도록.
 *   SPLIT_IRQCHIP=0 = 예전 (LAPIC 도 사용자 공간). */
#ifndef KVM_CAP_X86_APIC_BUS_CYCLES_NS
#define KVM_CAP_X86_APIC_BUS_CYCLES_NS 237
#endif
BOOLEAN kvm_backend_split(void) { return g_split; }
static void kvm_split_setup(void)
{
    const char *e = getenv("SPLIT_IRQCHIP");
    if ((e && *e == '0') || !machine_get()->has_lapic) return;
    struct kvm_enable_cap cap = { .cap = KVM_CAP_SPLIT_IRQCHIP };
    cap.args[0] = IOAPIC_PINS;                                 /* GSI 0-23 = IOAPIC 핀 (EOI 를 알릴 경로) */
    if (ioctl(g_vm_fd, KVM_ENABLE_CAP, &cap) < 0) { perror("kvm: KVM_CAP_SPLIT_IRQCHIP"); return; }
    g_split = TRUE;
    {   const char *ab = getenv("SPLIT_AVIC_BLOCK"); if (ab && *ab == '0') g_split_avic_block = FALSE; }
    /* §split-hole (12-13) — 우리가 LAPIC 을 쥔 동안 커널 LAPIC 은 하드웨어 끔이다.  KVM 은 기본 (쿼크 LAPIC_MMIO_HOLE) 으로 그 창의
     *   접근을 사용자 공간에 넘기지 않고 안에서 끝낸다 (읽기 = FF · 쓰기 = 버림) — JIT 의 묶이지 않은 리프가 HV 에서 돈 XP 의 TPR
     *   접근이 lapic.c 에 안 와서 IRQL 이 어긋났다 (XP JIT_ONLY 부팅 블루스크린 0xA · 12-13).  끄면 그 창이 MMIO exit 로 온다.
     *   AVIC 이 켜진 호스트는 이것만으로 모자라다 — kvm_guest_debug_apply 의 BLOCKIRQ (§split-avic). */
    {   struct kvm_enable_cap q = { .cap = KVM_CAP_DISABLE_QUIRKS2 };
        q.args[0] = KVM_X86_QUIRK_LAPIC_MMIO_HOLE;
        if (ioctl(g_vm_fd, KVM_ENABLE_CAP, &q) < 0) serial_printf("[split-irqchip] ★LAPIC_MMIO_HOLE 쿼크를 못 끔 — 우리가 쥔 동안의 HV TPR 접근이 사라진다\n"); }
    UINT64 khz = cpu_clock()->bus_khz ? cpu_clock()->bus_khz : 100000u;
    UINT64 ns = (1000000u + khz / 2) / khz;
    struct kvm_enable_cap bc = { .cap = KVM_CAP_X86_APIC_BUS_CYCLES_NS };
    bc.args[0] = ns ? ns : 1;
    int brc = ioctl(g_vm_fd, KVM_ENABLE_CAP, &bc);
    serial_printf("[split-irqchip] 켬 — 로컬 APIC = KVM (HV 엔진) · 버스 %lu kHz → %lu ns/주기%a%a\n", khz, (UINT64)bc.args[0],
                  brc < 0 ? " (★APIC_BUS_CYCLES_NS 실패 — KVM 기본 1 ns)" : "",
                  (1000000u % khz) ? " (★버스 주기가 ns 정수가 아님 — 엔진 사이 타이머 속도가 조금 다름)" : "");
}
/* ★§kirq (12-11 · 사용자 결정 «커널 irqchip 으로») — 로컬 APIC 없는 머신의 HV 엔진에서 8259 쌍 · 8254 를 KVM 커널 것으로
 *   (KVM_CREATE_IRQCHIP + KVM_CREATE_PIT2).  왜 · 꼴 = src/guest/irq/kirq.h.  여기는 ioctl 만.
 *   · 만드는 조건: 로컬 APIC 없는 머신 · 시작 모델 HV_ONLY · KERNEL_IRQCHIP≠0.  (HYBRID · JIT 시작은 예전 길 — HYBRID 의 잦은 넘김마다
 *     KVM_SET_PIT2 가 카운터 0 의 위상을 새로 시작한다 · 따로 다룬다.)
 *   · 커널 LAPIC 은 하드웨어 끔 (kvm_model_apic_base 의 cur & ~0x800) — 8259 의 INTR 을 커널이 바로 받는다 (kvm_apic_accept_pic_intr).
 *   · PIT2 flags 0 = 61h 는 우리 것 (스피커 · 리프레시 토글).  재주입 (KVM 기본 · QEMU 의 lost_tick_policy=delay 와 같음). */
static BOOLEAN g_kirq, g_kpit, g_kosa;
/* ★§kpit-late (12-11 사용자 결정) — 정품 커널: POST 동안은 8254 가 우리 것 (실 Award 14h 의 카운터 2 GATE 시험), 부트 섹터 (선형 0x7C00)
 *   에 닿으면 KVM PIT 를 만들어 넘긴다.  그 뒤 게스트가 «GATE 낮음 = 카운터 2 멈춤» 에 기대면 실기와 다른 값을 본다 (QEMU-KVM 과 같은
 *   처지) — 대가는 사용자가 받아들였다.  감지 = HV 의 DR0 실행 중단점 (아래 kvm_guest_debug_apply) + JIT 의 0x7C00 블록 번역
 *   (HYBRID 에서 부트 섹터가 JIT 에서 돌 때 · kvm_boot_sector_seen).  KVM PIT 는 한번 만들면 못 없앤다 — 전체 리셋은 VMM 을 다시
 *   띄우니 상관없고, CPU 만의 리셋은 vm_reset.c (§kpit-late).  `KIRQ_PIT_LATE=0` = 예전 (8259 만 커널).
 *   ★HYBRID 로 시작한 판은 부트 섹터가 아니라 더 뒤다 — 아래 §kpit-win. */
static BOOLEAN g_kpit_late;
static volatile BOOLEAN g_boot_bp, g_kpit_promote;
/* §kpit-win — stock kernel · HYBRID start: a kernel 8254 restarts its cycle at every JIT → HV handoff (§kirq-align waits · loses guest time),
 *   so the 8254 stays ours until a protected-mode OS is up (paging on · IDT in kernel space) or the run leaves HYBRID for HV_ONLY.
 *   DOS games keep ours · Win9x gets the kernel's.  It cannot be undone (KVM never removes its PIT).  KPIT_WIN=0 = at the boot sector. */
static BOOLEAN g_kpit_win, g_kpit_win_mode, g_boot_passed;
static const char *g_kpit_why = "부트 섹터 (0x7C00) 도달";
BOOLEAN kvm_backend_kpit_win(void) { return g_kpit_win_mode; }   /* §kpit-win start — the switch rules follow it (hyb_meter.c fx_dflt) */
BOOLEAN kvm_backend_kpit_late(void) { return g_kpit_late; }
void kvm_boot_sector_seen(void)
{
    if (!g_boot_bp) return;
    g_boot_bp = FALSE; g_boot_passed = TRUE;
    if (!g_kpit_win) g_kpit_promote = TRUE;
}
BOOLEAN kvm_backend_kirq(void) { return g_kirq; }
BOOLEAN kvm_backend_kpit(void) { return g_kpit; }   /* the 8254 too (KIRQ_PIT=0 = only the 8259 pair) */
BOOLEAN kvm_backend_kosa(void) { return g_kpit && g_kosa; }   /* §kirq-pit — our bundled kernel: GATE + phase (appliance/kernel/patches) */
#ifndef KVM_PIT_FLAGS_OSA_PHASE
#define KVM_PIT_FLAGS_OSA_PHASE 0x40000000
#define KVM_PIT_FLAGS_OSA_GATE2 0x20000000
#endif
/* §kpit-reinject (12-12 · Win98 그림판 HV 크래시 가름) — KVM PIT 는 기본이 «잃은 틱 다시 넣기» (EOI 뒤 곧바로 밀린 IRQ0) 다.
 *   KPIT_REINJECT=0 이면 끈다 (KVM_REINJECT_CONTROL · QEMU 의 kvm-pit.lost_tick_policy=discard 와 같다).  기본 = 정품 커널에선 주기를 보고 (§dmx-nest). */
/* §kpit-watch (12-12 · 같은 조사) — KPIT_WATCH=1 이면 200 ms 마다 KVM_GET_PIT2 로 카운터 0 의 읽기·쓰기 상태 (플립플롭 · 래치) 를
 *   읽어 «바뀔 때만» 적는다.  나쁜 부팅에서 read_state · count_latched 가 어긋나 남는지 본다.  기본 꺼짐. */
static void *kpit_watch_thread(void *arg)
{
    /* 12-12 늘림 — 세 채널 전부 (흐르는 count_load_time · latched 값 빼고) · PIT 플래그 · 8259 두 칩의 설정 (IRR·ISR 은 흐르니 뺌) 을
     *   바뀔 때마다 적는다.  복원한 나쁜 판과 라이브 좋은 판의 «가만히 있는 상태» 를 맞대 본다. */
    (void)arg; static int last[64]; memset(last, 0xff, sizeof last); UINT64 n = 0;
    for (;;) {
        usleep(200000); n++;
        struct kvm_pit_state2 st; memset(&st, 0, sizeof st);
        if (ioctl(g_vm_fd, KVM_GET_PIT2, &st) < 0) continue;
        int cur[64]; int k = 0; memset(cur, 0, sizeof cur);
        for (int i = 0; i < 3; i++) {
            const struct kvm_pit_channel_state *c = &st.channels[i];
            cur[k++] = c->count; cur[k++] = c->read_state; cur[k++] = c->write_state; cur[k++] = c->write_latch; cur[k++] = c->rw_mode;
            cur[k++] = c->mode; cur[k++] = c->bcd; cur[k++] = c->gate; cur[k++] = c->count_latched; cur[k++] = c->status_latched;
        }
        cur[k++] = (int)st.flags;
        for (int chip = 0; chip < 2; chip++) {
            struct kvm_irqchip ic; memset(&ic, 0, sizeof ic); ic.chip_id = chip;
            if (ioctl(g_vm_fd, KVM_GET_IRQCHIP, &ic) < 0) { k += 12; continue; }
            const struct kvm_pic_state *p = &ic.chip.pic;
            cur[k++] = p->imr; cur[k++] = p->priority_add; cur[k++] = p->irq_base; cur[k++] = p->read_reg_select; cur[k++] = p->poll;
            cur[k++] = p->special_mask; cur[k++] = p->init_state; cur[k++] = p->auto_eoi; cur[k++] = p->rotate_on_auto_eoi;
            cur[k++] = p->special_fully_nested_mode; cur[k++] = p->init4; cur[k++] = p->elcr;
        }
        if (memcmp(cur, last, sizeof cur)) {
            char b[640]; int o = 0;
            for (int i = 0; i < 3; i++) { const int *c = &cur[i * 10];
                o += snprintf(b + o, sizeof b - o, " ch%d[cnt %d rs %d ws %d wl %d rw %d m %d bcd %d g %d cl %d sl %d]", i, c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9]); }
            o += snprintf(b + o, sizeof b - o, " fl %x", cur[30]);
            for (int chip = 0; chip < 2; chip++) { const int *p = &cur[31 + chip * 12];
                o += snprintf(b + o, sizeof b - o, " pic%d[imr %x pa %d base %x rrs %d poll %d smm %d init %d aeoi %d raeoi %d sfnm %d i4 %d elcr %x]",
                              chip, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11]); }
            serial_printf("[kpit-watch] t=%u.%u s%s\n", (unsigned)(n / 5), (unsigned)(n % 5) * 2, b);
            memcpy(last, cur, sizeof cur);
        }
    }
    return NULL;
}
/* ★§dmx-nest (12-17 사용자) — 정품 커널의 KVM PIT 는 밀린 틱을 ACK 마다 «곧바로» 다시 세워 IRQ0 이 겹친다: DMX (Heretic · 140 Hz) 는 네 겹째에 EOI 를
 *   빠뜨려 타이머가 영영 막힌다 (소리 반복 · 호스트가 바쁠 때).  다시 넣기를 늘 끄면 빠른 타이머 (1000 Hz) 의 게스트 시계가 바쁜 호스트에서 36–39 % 늦는다.
 *   그래서 카운터 0 의 주기가 KPIT_SLOW_US 이상일 때만 끈다 — 주기는 커널 안에서 바뀌므로 100 ms 마다 읽는다.  빠른 타이머에는 예전 위험이 남는다.
 *   번들 커널은 제외 (간격은 커널 패치의 자리).  KPIT_REINJECT=1/0 = 늘 켬/끔. */
#define KPIT_SLOW_US 3500u
static void kpit_reinject_set(BOOLEAN on)
{
    struct kvm_reinject_control rc; memset(&rc, 0, sizeof rc); rc.pit_reinject = on;
    if (ioctl(g_vm_fd, KVM_REINJECT_CONTROL, &rc) < 0) { static int n; if (n++ < 4) perror("kvm: KVM_REINJECT_CONTROL"); }
}
static void kpit_rate_tick(void *arg, UINT64 sched)
{
    static int cur = 1; static unsigned n; (void)arg; (void)sched;                       /* KVM_CREATE_PIT2 = 켬 */
    if (!kirq_kernel()) return;                                              /* 우리 것인 동안은 커널 PIT 가 쉰다 */
    struct kvm_pit_state2 st; memset(&st, 0, sizeof st);
    if (ioctl(g_vm_fd, KVM_GET_PIT2, &st) < 0) return;
    const UINT32 cnt = st.channels[0].count ? st.channels[0].count : 65536u;
    const UINT32 us  = (UINT32)((UINT64)cnt * 1000000u / 1193182u);
    const int want = us < KPIT_SLOW_US;
    if (want == cur) return;
    cur = want; kpit_reinject_set(want != 0);
    if (n++ < 8) serial_printf("[kirq] §dmx-nest — 카운터 0 주기 %u us: 밀린 틱 다시 넣기 %a\n", (UINT64)us, want ? "켬" : "끔");
}
static void kpit_floor_lower(void);
static void kvm_kpit_reinject_knob(void)
{
    {   const char *w = getenv("KPIT_WATCH"); static int started;
        if (w && *w == '1' && !started) { pthread_t t; started = 1; pthread_create(&t, NULL, kpit_watch_thread, NULL); pthread_detach(t); } }
    const char *e = getenv("KPIT_REINJECT");
    if (!e || !*e) { if (!g_kosa) timer_register_host(kpit_rate_tick, NULL, 100000); return; }
    if (*e != '0') return;
    kpit_reinject_set(FALSE);
    serial_printf("[kirq] §kpit-reinject — KVM PIT 잃은 틱 다시 넣기 끔 (KPIT_REINJECT=0)\n");
}
static void kvm_kirq_setup(void)
{
    const char *e = getenv("KERNEL_IRQCHIP");
    if ((e && *e == '0') || machine_get()->has_lapic || g_split) return;
    {   extern BOOLEAN vcpu_hybrid_boot(void); extern BOOLEAN g_vm_soft;
        const char *src = NULL;
        const vcpu_cpu_t m = vcpu_cpu_decide(&src);               /* vcpu_cpu_select 와 같은 판정 (그것은 아직 안 돌았다) */
        if ((m != VCPU_CPU_HV_ONLY && !vcpu_hybrid_boot()) || g_vm_soft) {   /* HV_ONLY · HYBRID 시작 (§kirq-align) */
            serial_printf("[kirq] 꺼짐 — 시작 모델 %a (HV_ONLY · HYBRID 에서만)\n", vcpu_cpu_name(m));
            return;
        }
    }
    if (ioctl(g_vm_fd, KVM_CREATE_IRQCHIP, 0) < 0) { perror("kvm: KVM_CREATE_IRQCHIP"); return; }
    /* ★§kirq-pit (12-11 사용자: 기본 = 8259 만 커널) — 정품 KVM 의 PIT 는 카운터 2 의 GATE 를 무시한다 (모드 0/2/3/4 가 GATE 낮아도
     *   센다 · 실 Award POST 14h 8254 시험이 «타이머 고장» 으로 멈춘다).  우리 번들 커널은 그것을 고친다 (appliance/kernel/patches ·
     *   표식 /sys/module/kvm/parameters/osa_pit_gate) — 그 커널이면 8254 도 커널.  KIRQ_PIT=1 = 강제 켬 (시험) · =0 = 강제 끔. */
    const char *ep = getenv("KIRQ_PIT");
    g_kosa = access("/sys/module/kvm/parameters/osa_pit_gate", F_OK) == 0;
    g_kpit = ep && *ep ? *ep != '0' : g_kosa;
    {   const char *el = getenv("KIRQ_PIT_LATE");
        g_kpit_late = !g_kpit && !(ep && *ep) && !(el && *el == '0');
        {   extern BOOLEAN vcpu_hybrid_boot(void); const char *w = getenv("KPIT_WIN");
            g_kpit_win = g_kpit_late && vcpu_hybrid_boot() && !(w && *w == '0'); }
        g_kpit_win_mode = g_kpit_win; g_boot_bp = g_kpit_late; }
    struct kvm_pit_config pc; memset(&pc, 0, sizeof pc);
    if (g_kpit && ioctl(g_vm_fd, KVM_CREATE_PIT2, &pc) < 0) {
        perror("kvm: KVM_CREATE_PIT2");
        serial_printf("[kirq] ★PIT2 실패 — irqchip 은 이미 커널에 있다 (되돌릴 수 없음) · 중단\n");
        abort();
    }
    if (g_kpit) { kvm_kpit_reinject_knob(); kpit_floor_lower(); }
    g_kirq = TRUE;
    serial_printf(g_kpit ? (g_kosa ? "[kirq] 켬 — 8259 쌍 · 8254 = KVM 커널 (HV 엔진 · 번들 커널의 GATE · 위상) · 61h 는 우리\n"
                                   : "[kirq] 켬 — 8259 쌍 · 8254 = KVM 커널 (HV 엔진 · ★정품 커널 PIT — GATE 무시) · 61h 는 우리\n")
                         : g_kpit_win ? "[kirq] 켬 — 8259 쌍 = KVM 커널 (HV 엔진) · 8254 는 우리 → 보호 모드 OS 가 뜨거나 HV_ONLY 로 바뀌면 KVM 커널 (§kpit-win · KPIT_WIN=0 = 부트 섹터에서)\n"
                         : g_kpit_late ? "[kirq] 켬 — 8259 쌍 = KVM 커널 (HV 엔진) · 8254 는 POST 동안 우리 → 부트 섹터에서 KVM 커널 (§kpit-late · 정품 커널 PIT 는 GATE 를 모른다)\n"
                         : "[kirq] 켬 — 8259 쌍 = KVM 커널 (HV 엔진) · 8254 는 우리 (KIRQ_PIT=1 = 강제)\n");
}
/* ★§kpit-floor (2027-01-01 사용자: 삼국지 무장쟁패 — HV · Hybrid 에서 소리가 느리고 뭉개짐) — KVM 의 8254 는 주기 타이머를
 *   min_timer_period_us (기본 200 µs = 5000 Hz) 아래로 못 가게 자른다 (i8254.c create_pit_timer).  IRQ0 처리기에서 소리를 한 점씩
 *   내는 도스 게임은 8 kHz 넘게 걸므로 (이 게임 8008 Hz) 소리도, 그 틱을 세어 만드는 게임의 시계도 그만큼 느려졌다.
 *   우리 번들 커널이면 20 µs (50 kHz) 로 낮춘다.  남의 커널 (리눅스 박스) 의 설정은 root 여도 안 건드린다 — 거기선 읽기만 하고,
 *   걸리면 Hybrid 가 JIT 으로 간다 (hyb_meter.c §irq-keepup). */
#define KPIT_FLOOR_PATH "/sys/module/kvm/parameters/min_timer_period_us"
static void kpit_floor_lower(void)
{
    if (!g_kosa) return;
    const int fd = open(KPIT_FLOOR_PATH, O_WRONLY | O_CLOEXEC);
    const BOOLEAN ok = fd >= 0 && write(fd, "20", 2) == 2;
    if (fd >= 0) close(fd);
    serial_printf("[kirq] §kpit-floor — KVM 타이머 주기 하한 %u µs%a\n", kvm_backend_kpit_floor_ns() / 1000u, ok ? "" : " (★못 낮춤)");
}
UINT64 kvm_backend_kpit_floor_ns(void)
{
    static UINT64 ns; static BOOLEAN got;
    if (!got) {
        char b[16] = ""; const int fd = open(KPIT_FLOOR_PATH, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { if (read(fd, b, sizeof b - 1) < 0) b[0] = 0; close(fd); }
        ns = strtoull(b, NULL, 10) * 1000u; got = TRUE;          /* 못 읽으면 0 = 하한 모름 */
    }
    return ns;
}
void kvm_backend_irq_line(UINT8 irq, BOOLEAN level)
{
    struct kvm_irq_level l = { .irq = irq, .level = level ? 1 : 0 };
    if (ioctl(g_vm_fd, KVM_IRQ_LINE, &l) < 0) { static int n; if (n++ < 4) perror("KVM_IRQ_LINE"); }
}
_Static_assert(sizeof(kirq_pic_t) == sizeof(struct kvm_pic_state), "kirq_pic_t = kvm_pic_state");
BOOLEAN kvm_backend_kpic_get(int slave, kirq_pic_t *o)
{
    struct kvm_irqchip c; memset(&c, 0, sizeof c);
    c.chip_id = slave ? KVM_IRQCHIP_PIC_SLAVE : KVM_IRQCHIP_PIC_MASTER;
    if (!g_kirq || ioctl(g_vm_fd, KVM_GET_IRQCHIP, &c) < 0) { if (g_kirq) perror("KVM_GET_IRQCHIP"); return FALSE; }
    memcpy(o, &c.chip.pic, sizeof *o);
    return TRUE;
}
BOOLEAN kvm_backend_kpic_set(int slave, const kirq_pic_t *o)
{
    struct kvm_irqchip c; memset(&c, 0, sizeof c);
    c.chip_id = slave ? KVM_IRQCHIP_PIC_SLAVE : KVM_IRQCHIP_PIC_MASTER;
    memcpy(&c.chip.pic, o, sizeof *o);
    if (!g_kirq || ioctl(g_vm_fd, KVM_SET_IRQCHIP, &c) < 0) { if (g_kirq) perror("KVM_SET_IRQCHIP"); return FALSE; }
    return TRUE;
}
BOOLEAN kvm_backend_kpit_get(kirq_pit_t *o)
{
    struct kvm_pit_state2 st; memset(&st, 0, sizeof st);
    if (!g_kirq || ioctl(g_vm_fd, KVM_GET_PIT2, &st) < 0) { if (g_kirq) perror("KVM_GET_PIT2"); return FALSE; }
    for (int i = 0; i < 3; i++) {
        const struct kvm_pit_channel_state *c = &st.channels[i];
        kirq_pit_ch_t *d = &o->ch[i];
        d->count = c->count; d->latched_count = c->latched_count; d->count_latched = c->count_latched;
        d->status_latched = c->status_latched; d->status = c->status; d->read_state = c->read_state;
        d->write_state = c->write_state; d->write_latch = c->write_latch; d->rw_mode = c->rw_mode; d->mode = c->mode;
        d->bcd = c->bcd; d->gate = c->gate; d->count_load_time = c->count_load_time;
    }
    o->flags = st.flags;
    return TRUE;
}
BOOLEAN kvm_backend_kpit_set(const kirq_pit_t *o)
{
    struct kvm_pit_state2 st; memset(&st, 0, sizeof st);
    for (int i = 0; i < 3; i++) {
        struct kvm_pit_channel_state *c = &st.channels[i];
        const kirq_pit_ch_t *d = &o->ch[i];
        c->count = d->count; c->latched_count = d->latched_count; c->count_latched = d->count_latched;
        c->status_latched = d->status_latched; c->status = d->status; c->read_state = d->read_state;
        c->write_state = d->write_state; c->write_latch = d->write_latch; c->rw_mode = d->rw_mode; c->mode = d->mode;
        c->bcd = d->bcd; c->gate = d->gate; c->count_load_time = d->count_load_time;
    }
    st.flags = o->flags & ~KVM_PIT_FLAGS_HPET_LEGACY;
    if (g_kosa) st.flags |= KVM_PIT_FLAGS_OSA_PHASE;          /* count_load_time 그대로 (카운터 0 = 위상) */
    if (!g_kirq || ioctl(g_vm_fd, KVM_SET_PIT2, &st) < 0) { if (g_kirq) perror("KVM_SET_PIT2"); return FALSE; }
    return TRUE;
}
/* §kirq-pit — counter 2's GATE alone (61h bit 0 is ours) · the patched kernel applies the 8254's edge semantics. */
BOOLEAN kvm_backend_kpit_gate2(UINT8 gate)
{
    struct kvm_pit_state2 st; memset(&st, 0, sizeof st);
    st.flags = KVM_PIT_FLAGS_OSA_GATE2; st.channels[2].gate = gate ? 1 : 0;
    if (!g_kirq || !g_kosa || ioctl(g_vm_fd, KVM_SET_PIT2, &st) < 0) { if (g_kirq && g_kosa) perror("KVM_SET_PIT2 gate2"); return FALSE; }
    return TRUE;
}
INT64 kvm_backend_kclock_ns(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);   /* = ktime_get() (count_load_time) */
    return (INT64)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

/* 커널 LAPIC 의 하드웨어 켬 (IA32_APIC_BASE bit 11) — 우리가 쥐는 동안 끈다 (kvm_model_apic_base). */
void kvm_backend_apic_hw(BOOLEAN en)
{
    extern vcpu_t *vcpu;
    if (!g_split || !vcpu || !KV(vcpu)) return;
    UINT64 b = lapic_base_msr();
    if (!en) b &= ~0x800ull;
    UINT8 mbuf[sizeof(struct kvm_msrs) + sizeof(struct kvm_msr_entry)];
    struct kvm_msrs *m = (struct kvm_msrs *)mbuf;
    memset(mbuf, 0, sizeof mbuf);
    m->nmsrs = 1; m->entries[0].index = 0x1B; m->entries[0].data = b;
    if (ioctl(KV(vcpu)->vcpufd, KVM_SET_MSRS, m) != 1) perror("KVM_SET_MSRS apic_base (split)");
    SR(KV(vcpu)).apic_base = b;           /* the cache follows (a later full push restates kvm_model_apic_base) */
}
/* §split-irqchip — 커널이 쥔 HLT 를 깨운다 (LAPIC 을 우리에게 넘길 때 · 보통은 kvm_backend_switch_blocked 가 HALTED 면 넘기지
 *   않으므로 강제 전환에서만).  게스트는 HLT 다음부터 간다 — 가짜 깨어남 (유휴 루프의 HLT 라 무해). */
void kvm_backend_mp_wake(void)
{
    extern vcpu_t *vcpu;
    if ((!g_split && !g_kirq) || !vcpu || !KV(vcpu)) return;
    struct kvm_mp_state mp;
    if (ioctl(KV(vcpu)->vcpufd, KVM_GET_MP_STATE, &mp) < 0 || mp.mp_state != KVM_MP_STATE_HALTED) return;
    static unsigned n; if (n++ < 4) serial_printf("[split-irqchip] 커널의 HLT 를 깨우고 넘김 (#%u)\n", n);
    mp.mp_state = KVM_MP_STATE_RUNNABLE;
    if (ioctl(KV(vcpu)->vcpufd, KVM_SET_MP_STATE, &mp) < 0) perror("KVM_SET_MP_STATE");
}
/* 로컬 APIC 레지스터 쪽 (KVM_GET/SET_LAPIC 의 1 KB) — apic_bus.c 가 부른다 (vCPU 스레드). */
BOOLEAN kvm_backend_lapic_get(UINT8 *regs)
{
    extern vcpu_t *vcpu;
    if (!g_split || !vcpu || !KV(vcpu)) return FALSE;
    struct kvm_lapic_state st;
    if (ioctl(KV(vcpu)->vcpufd, KVM_GET_LAPIC, &st) < 0) { perror("KVM_GET_LAPIC"); return FALSE; }
    memcpy(regs, st.regs, sizeof st.regs);
    return TRUE;
}
BOOLEAN kvm_backend_lapic_set(const UINT8 *regs)
{
    extern vcpu_t *vcpu;
    if (!g_split || !vcpu || !KV(vcpu)) return FALSE;
    struct kvm_lapic_state st;
    memcpy(st.regs, regs, sizeof st.regs);
    if (ioctl(KV(vcpu)->vcpufd, KVM_SET_LAPIC, &st) < 0) { perror("KVM_SET_LAPIC"); return FALSE; }
    return TRUE;
}
/* IOAPIC 메시지 하나 → 커널 LAPIC.  TRUE = 받음. */
BOOLEAN kvm_backend_msi(UINT8 dest, BOOLEAN logical, UINT8 mode, UINT8 vector, BOOLEAN level)
{
    struct kvm_msi m;
    memset(&m, 0, sizeof m);
    m.address_lo = 0xFEE00000u | ((UINT32)dest << 12) | (logical ? 1u << 2 : 0);
    m.data = vector | ((UINT32)mode << 8) | (1u << 14) | (level ? 1u << 15 : 0);
    int rc = ioctl(g_vm_fd, KVM_SIGNAL_MSI, &m);
    if (rc < 0) { static int n; if (n++ < 4) perror("KVM_SIGNAL_MSI"); return FALSE; }
    return rc > 0;
}
/* IOAPIC 의 레벨 핀 (안 가렸거나 EOI 를 기다리는) → GSI 경로 (KVM 이 그 벡터의 EOI 를 KVM_EXIT_IOAPIC_EOI 로 알린다).  같으면 안 보낸다. */
void kvm_backend_ioapic_routes(const UINT32 *lo, const UINT32 *hi, UINT32 n)
{
    if (!g_split) return;
    static struct { struct kvm_irq_routing h; struct kvm_irq_routing_entry e[IOAPIC_PINS]; } r, last;
    static BOOLEAN have;
    static UINT64 n_set;
    memset(&r, 0, sizeof r);
    for (UINT32 pin = 0; pin < n && pin < IOAPIC_PINS; pin++) {
        /* ★§mask-eoi (12-16) — 가린 핀도 RIRR (bit 14) 이 서 있으면 남긴다: 나간 인터럽트의 EOI 를 아직 기다린다.  리눅스의
         *   disable_irq 는 핀을 «가린 뒤» EOI 하므로, 빼면 KVM 이 그 EOI 를 안 알리고 RIRR 이 안 풀려 핀이 영영 막힌다
         *   (NE2000 «transmit queue timed out»). */
        if (!(lo[pin] & (1u << 15))) continue;                              /* 엣지 */
        if ((lo[pin] & (1u << 16)) && !(lo[pin] & (1u << 14))) continue;    /* 가렸고 기다리는 EOI 도 없다 */
        struct kvm_irq_routing_entry *x = &r.e[r.h.nr++];
        x->gsi = pin; x->type = KVM_IRQ_ROUTING_MSI;
        x->u.msi.address_lo = 0xFEE00000u | ((hi[pin] >> 24) << 12) | ((lo[pin] & (1u << 11)) ? 1u << 2 : 0);
        x->u.msi.data = (lo[pin] & 0xFFu) | (((lo[pin] >> 8) & 7u) << 8) | (1u << 15);
    }
    if (have && !memcmp(&r, &last, sizeof r)) return;
    if (ioctl(g_vm_fd, KVM_SET_GSI_ROUTING, &r) < 0) { perror("KVM_SET_GSI_ROUTING"); return; }
    last = r; have = TRUE;
    if (n_set++ < 8) serial_printf("[split-irqchip] IOAPIC 레벨 경로 %u 개 (#%lu)\n", (UINT64)r.h.nr, n_set);
}
/* §vapic — 커널 LAPIC 이 TPR 기록을 읽고 쓰는 곳 (0 = 끔). */
void kvm_backend_vapic_addr(UINT32 gpa)
{
    extern vcpu_t *vcpu;
    if (!g_split || !vcpu || !KV(vcpu)) return;
    struct kvm_vapic_addr va = { .vapic_addr = gpa };
    if (ioctl(KV(vcpu)->vcpufd, KVM_SET_VAPIC_ADDR, &va) < 0) perror("KVM_SET_VAPIC_ADDR");
}
/* HLT 로 커널 안에서 쉰 시간 (ns 누적 · 폴링 포함) — §hyb-meter 의 «쉼» (split 에서는 HLT exit 가 없다). */
static UINT64 g_kst_halt_off[3] = { ~0ull, ~0ull, ~0ull };
UINT64 kvm_backend_halt_ns(void);

/* ================================================================== */
/* Event injection / interrupt window (userspace-irqchip model)        */
/* ================================================================== */

/* DELIVER-TRACE state (DBG_CLASSES=KDELIV): vector queued via KVM_INTERRUPT
 * awaiting delivery confirmation at the next entry; -1 = none. */
static int g_deliver_track_vec = -1;
/* §engine-live — KVM 에 걸어 둔 외부 IRQ 가 아직 배달 확인 전인가.  KVM 은 그 벡터를 유저스페이스가 거둘 길을 안 준다 —
 * 엔진을 JIT 로 바꾸는 쪽은 이것이 풀릴 때까지 기다린다 (PIC ACK 는 확인 뒤라 JIT 이 PIC 에서 또 배달하면 두 번이 된다). */
BOOLEAN kvm_backend_extint_in_flight(void) { return g_deliver_track_vec >= 0; }
/* vcpu.c 의 HV → JIT 전환 문 (vCPU 스레드만 — vCPU fd ioctl).  pic.c 의 셈은 위 (값싼) 것을 쓴다. */
BOOLEAN kvm_backend_switch_blocked(void)
{
    if (g_deliver_track_vec >= 0) return TRUE;
    /* §split-irqchip — the kernel's APIC may have moved a vector IRR → ISR and queued it, not yet delivered (an exit during event
     *   delivery: KVM re-injects at the next entry).  A switch to the JIT then would leave that vector in service with its handler
     *   never run.  Same for a queued exception / NMI.  The switch waits a step, as for our own KVM_INTERRUPT. */
    extern vcpu_t *vcpu;
    if (((g_split && apic_bus_kernel()) || (g_kirq && kirq_kernel())) && vcpu && KV(vcpu)) {
        /* §split-irqchip — HLT 는 커널 안 (KVM_EXIT_HLT 없음): 커널이 vCPU 를 HALTED 로 쥐고 있으면 넘기지 않는다.  넘기면 JIT 이
         *   HLT 다음부터 달리다 인터럽트를 받고 (IF=0 · 핸들러 입구), 돌아온 HV 에서 커널은 아직 HALTED 라 IF=0 인 채 영영 잔다
         *   (XP HYBRID 로그온 뒤 멈춤 · 12-10).  쉬는 CPU 를 JIT 으로 옮길 까닭도 없다. */
        struct kvm_mp_state mp;
        if (ioctl(KV(vcpu)->vcpufd, KVM_GET_MP_STATE, &mp) == 0 && mp.mp_state == KVM_MP_STATE_HALTED) return TRUE;
        struct kvm_vcpu_events ev; memset(&ev, 0, sizeof ev);
        if (ioctl(KV(vcpu)->vcpufd, KVM_GET_VCPU_EVENTS, &ev) == 0 && (ev.interrupt.injected || ev.exception.injected || ev.nmi.injected)) {
            static unsigned n; if (n++ < 6) serial_printf("[split-irqchip] 엔진 전환 미룸 — 커널이 배달 중 (벡터 %x · 예외 %d · NMI %d)\n",
                                                         (UINT64)ev.interrupt.nr, (INT64)ev.exception.injected, (INT64)ev.nmi.injected);
            return TRUE;
        }
    }
    return FALSE;
}
/* §smm-switch — is the KVM vCPU inside SMM (KVM's own SMM: SMI raised natively on the HV)?  An engine switch then would hand the
 *   JIT a handler whose RSM it cannot match (its software SMM never entered) — vcpu.c defers the switch until RSM. */
static UINT32 kvm_msrs_xfer(vcpu_t *v, unsigned long req, const UINT32 *index, UINT64 *val_in, const UINT64 *val_out, UINT32 n);
/* §smm-switch — KVM's SMBASE (MSR 9Eh, host-initiated read/write): an SMBASE relocation KVM ran in-kernel is invisible to the
 *   software SMM (smm.c mirrors only the other way), so an engine switch carries it across (vcpu.c). */
BOOLEAN kvm_backend_smbase(UINT32 *get, const UINT32 *set)
{
    extern vcpu_t *vcpu;
    if (!vcpu || !KV(vcpu)) return FALSE;
    /* §hyb-swcost — what KVM holds, as last read or written here.  KVM moves it only by an RSM it runs, i.e. on the HV engine,
     *   and every HV → JIT switch reads it (get) — so at the JIT → HV switch the cache is KVM's value and an unchanged SMBASE
     *   costs no ioctl (the MSR write was ~4 µs of a ~5 µs switch · §5.18). */
    static BOOLEAN have; static UINT32 cached;
    UINT32 idx = 0x9E; UINT64 val = set ? *set : 0;
    if (set) {
        if (have && cached == *set) return TRUE;
        if (kvm_msrs_xfer(vcpu, KVM_SET_MSRS, &idx, NULL, &val, 1) != 1) return FALSE;
        have = TRUE; cached = *set; return TRUE;
    }
    if (kvm_msrs_xfer(vcpu, KVM_GET_MSRS, &idx, &val, NULL, 1) != 1) return FALSE;
    *get = (UINT32)val; have = TRUE; cached = (UINT32)val; return TRUE;
}
/* §tsc-mono — KVM 이 지금 내는 게스트 TSC (MSR 10h) */
BOOLEAN kvm_backend_guest_tsc(UINT64 *v)
{
    extern vcpu_t *vcpu;
    if (!vcpu || !KV(vcpu)) return FALSE;
    UINT32 idx = 0x10;
    return kvm_msrs_xfer(vcpu, KVM_GET_MSRS, &idx, v, NULL, 1) == 1;
}
BOOLEAN kvm_backend_in_smm(void)
{
    extern vcpu_t *vcpu;
    if (!vcpu || !KV(vcpu)) return FALSE;
    struct kvm_vcpu_events ev; memset(&ev, 0, sizeof ev);
    if (ioctl(KV(vcpu)->vcpufd, KVM_GET_VCPU_EVENTS, &ev) < 0) return FALSE;
    if (!(ev.flags & KVM_VCPUEVENT_VALID_SMM)) return FALSE;
    /* ★§smi-pending (12-08) — a raised but not yet taken SMI (KVM_SMI after an APM OUT · taken at the next KVM_RUN) is
     * SMM too, for the switch: XP booting from virtio-blk under HYBRID (SeaBIOS call32_smm · `out 0xb2; rep nop; hlt`)
     * switched to the JIT right after the OUT; the JIT ran on to the `hlt`, and the next leaf's KVM_RUN took the stale
     * SMI on the JIT's state → triple fault every boot (`[leaf-unbounded] exit=8 rip=fff0`).  12-05 (§ops-dtr-dirty)
     * this same check never fired — the switch then landed at timer kicks, not at the IO exit (§hyb-fast). */
    if (ev.smi.pending && !ev.smi.smm) {
        static unsigned n; if (n++ < 4) fprintf(stderr, "[smi-pending] 전환 미룸 — KVM 에 밀린 SMI (#%u)\n", n);
    }
    return ev.smi.smm || ev.smi.pending;
}
int     kvm_backend_extint_in_flight_vec(void) { return g_deliver_track_vec; }   /* §irq-relatch (pic.c) */

/* Vector whose delivery vmrun CONFIRMED since the run loop last drained it (-1 =
 * none).  The PIC ACK that this confirmation gates is the run loop's job (the
 * facility has no PIC); kvm_irq_delivered_vector() hands the vector over and the
 * run loop ACKs it.  See vm_ops.irq_delivered_vector. */
static int g_delivered_vec = -1;
static UINT32 g_kd_period;     /* §kstat-dump (아래) — 0 = 꺼짐 */
static UINT32 g_kd_inj[256];   /* §kstat-dump — 게스트에 넣은 외부 인터럽트 벡터별 누적 (KSTAT_PERIOD 일 때만 센다) */
static UINT32 g_kd_port[65536];                    /* §kstat-dump — io exit 포트별 (찍을 때마다 비움 = 구간 수) */
#define KD_MM 4096
static UINT64 g_kd_mm_a[KD_MM]; static UINT32 g_kd_mm_n[KD_MM];   /* §kstat-dump — MMIO exit 주소 (16 B 단위 · 끝 비트 = 쓰기) 별 (구간 수) */
static void kd_note_exit(const struct kvm_run *r)
{
    if (r->exit_reason == KVM_EXIT_IO) { g_kd_port[r->io.port]++; return; }
    if (r->exit_reason != KVM_EXIT_MMIO) return;
    const UINT64 a = (r->mmio.phys_addr & ~0xFull) | (r->mmio.is_write ? 1 : 0);
    for (UINT32 h = (UINT32)((a >> 4) * 2654435761u) % KD_MM, i = 0; i < KD_MM; i++, h = (h + 1) % KD_MM) {
        if (g_kd_mm_a[h] == a && g_kd_mm_n[h]) { g_kd_mm_n[h]++; return; }
        if (!g_kd_mm_n[h]) { g_kd_mm_a[h] = a; g_kd_mm_n[h] = 1; return; }
    }
}

static void kvm_inject_event(vcpu_t *v, UINT8 vector, UINT8 type,
                             UINT32 err_code, BOOLEAN has_err)
{
    kvm_vcpu_t *k = KV(v);
    if (type == VM_EVENT_KIND_EXTINT) {
        /* Hardware IRQ from our software PIC: KVM_INTERRUPT queues one vector
         * for delivery when the guest is interruptible (no in-kernel irqchip).
         * KVM holds exactly ONE undelivered interrupt; a second KVM_INTERRUPT
         * before it is taken returns -EEXIST.  The caller already ACKed this
         * vector in the PIC (pic_get_pending_vector moved IRR->ISR), so silently
         * dropping it on EEXIST would leave that ISR bit set forever — fully-
         * nested priority then blocks the line permanently (observed: keyboard
         * IRQ1 wedges, character stuck / no further input while PIT keeps the
         * screen alive).  So on EEXIST, UNDO the ACK (ISR->IRR) and request an
         * interrupt window; the line is re-ACKed and injected once KVM has
         * delivered the in-flight one. */
        if (g_split && !k->run->ready_for_interrupt_injection) {   /* §split-irqchip — 커널 LAPIC 이 8259 를 지금 안 받는다 (또는 다른 것이 걸림) */
            k->run->request_interrupt_window = 1;
            return;
        }
        struct kvm_interrupt irq = { .irq = vector };
        int rc = ioctl(k->vcpufd, KVM_INTERRUPT, &irq);
        int e  = rc < 0 ? errno : 0;
        lapic_irqlog('I', vector, rc < 0 ? -e : 0);
        debug_printf(DBG_CLS_KIRQ, "[irq-trace] vec=%x rc=%d %a ready=%d if=%d\n",
                     (UINT64)vector, (INT64)rc, e == EEXIST ? "EEXIST" : e ? "err" : "ok",
                     (UINT64)k->run->ready_for_interrupt_injection,
                     (UINT64)((vcpu_rflags(v) >> 9) & 1));
        if (rc < 0) {
            if (e == EEXIST) {
                /* KVM already holds an undelivered IRQ.  We use deferred ACK
                 * (irq_dispatch PEEKs), so nothing was ACKed for THIS vector —
                 * do NOT unget.  Just (re)request a window; the in-flight vector
                 * (g_deliver_track_vec) is ACKed on its own delivery. */
                k->run->request_interrupt_window = 1;
            } else {
                perror("KVM_INTERRUPT");
            }
        } else {
            /* Queued.  The PIC is NOT ACKed yet (deferred) — kvm_vmrun confirms
             * delivery and then calls pic_ack_vector().  Track the vector that is
             * awaiting that confirmation. */
            g_deliver_track_vec = vector;
            if (g_kd_period) g_kd_inj[vector]++;
        }
        return;
    }
    /* Exceptions / NMI / software INT: KVM_SET_VCPU_EVENTS.  Read-modify-write so
     * a separately-queued KVM_INTERRUPT (hardware IRQ awaiting delivery) is
     * preserved across the exception injection. */
    struct kvm_vcpu_events ev;
    memset(&ev, 0, sizeof ev);
    if (ioctl(k->vcpufd, KVM_GET_VCPU_EVENTS, &ev) < 0) perror("KVM_GET_VCPU_EVENTS");
    ev.exception.injected      = 1;
    ev.exception.nr            = vector;
    ev.exception.has_error_code = has_err ? 1 : 0;
    ev.exception.error_code    = err_code;
    k->sync_ok = FALSE;   /* §sync-regs */
    lapic_irqlog('V', ev.interrupt.injected ? ev.interrupt.nr : -1, 1); if (ioctl(k->vcpufd, KVM_SET_VCPU_EVENTS, &ev) < 0) perror("KVM_SET_VCPU_EVENTS");
}

/* Assert SMI# — KVM enters SMM natively (saves the SMM state map at SMBASE,
 * jumps real-mode to SMBASE+0x8000, and handles RSM in-kernel).  Returns TRUE
 * so the chipset SMI path does NOT also run smm.c's software SMM (which depends
 * on a VM_EXIT_RSM intercept KVM never delivers). */
static BOOLEAN kvm_raise_smi(vcpu_t *v)
{
    if (!g_smm_as) return FALSE;   /* no SMM address space → use software SMM */
    lapic_irqlog('S', 0, 0);
    if (ioctl(KV(v)->vcpufd, KVM_SMI) < 0) { perror("KVM_SMI"); return FALSE; }
    return TRUE;
}

/* Read an MSR mirroring a guest RDMSR.  KVM_GET_MSRS returns the count of
 * entries it filled, so for a single request r==1 means success and r==0 means
 * KVM rejected the index (the guest's RDMSR would #GP — the JIT then
 * reflects #GP(0)).  The value is KVM's modeled MSR state, identical to what the
 * guest reads natively when KVM services the RDMSR in-kernel. */
static BOOLEAN kvm_read_msr(vcpu_t *v, UINT32 index, UINT64 *value)
{
    struct { struct kvm_msrs hdr; struct kvm_msr_entry e[1]; } buf;
    memset(&buf, 0, sizeof buf);
    buf.hdr.nmsrs   = 1;
    buf.e[0].index  = index;
    if (ioctl(KV(v)->vcpufd, KVM_GET_MSRS, &buf.hdr) != 1) return FALSE;
    *value = buf.e[0].data;
    return TRUE;
}

/* §msr-handoff — the whole set in one ioctl each way (vm.h msrs_get/msrs_set). */
#define KVM_MSR_BATCH_MAX 64u
static UINT32 kvm_msrs_xfer(vcpu_t *v, unsigned long req, const UINT32 *index, UINT64 *val_in, const UINT64 *val_out, UINT32 n)
{
    struct { struct kvm_msrs hdr; struct kvm_msr_entry e[KVM_MSR_BATCH_MAX]; } buf;
    if (n > KVM_MSR_BATCH_MAX) n = KVM_MSR_BATCH_MAX;
    memset(&buf, 0, sizeof buf);
    buf.hdr.nmsrs = n;
    for (UINT32 i = 0; i < n; i++) { buf.e[i].index = index[i]; if (val_out) buf.e[i].data = val_out[i]; }
    if (req == KVM_SET_MSRS) KV(v)->sync_ok = FALSE;   /* §sync-regs — EFER 는 sregs 에도 있다 */
    int r = ioctl(KV(v)->vcpufd, req, &buf.hdr);
    if (r < 0) return 0;
    if (val_in) for (int i = 0; i < r; i++) val_in[i] = buf.e[i].data;
    return (UINT32)r;
}
static UINT32 kvm_msrs_get(vcpu_t *v, const UINT32 *index, UINT64 *value, UINT32 n)
{ return kvm_msrs_xfer(v, KVM_GET_MSRS, index, value, NULL, n); }
static UINT32 kvm_msrs_set(vcpu_t *v, const UINT32 *index, const UINT64 *value, UINT32 n)
{ return kvm_msrs_xfer(v, KVM_SET_MSRS, index, NULL, value, n); }

/* Write an MSR mirroring a guest WRMSR.  KVM_SET_MSRS returns the count of
 * entries it accepted: r==1 success, r==0 a rejected index (guest #GP). */
static BOOLEAN kvm_write_msr(vcpu_t *v, UINT32 index, UINT64 value)
{
    struct { struct kvm_msrs hdr; struct kvm_msr_entry e[1]; } buf;
    memset(&buf, 0, sizeof buf);
    buf.hdr.nmsrs  = 1;
    buf.e[0].index = index;
    buf.e[0].data  = value;
    KV(v)->sync_ok = FALSE;   /* §sync-regs — EFER 는 sregs 에도 있다 */
    return ioctl(KV(v)->vcpufd, KVM_SET_MSRS, &buf.hdr) == 1;
}

/* §guest-tsc (docs/cpu/DESIGN-GUEST-TSC.md) — make the CPU compute the same
 * counter the JIT does: guest = scale(host) + offset, scale() in KVM's own fixed
 * point.  KVM does not report that width, so it is taken from the vendor: the
 * SVM TSC ratio MSR is 8.32, the VMX TSC multiplier 16.48 (kvm_caps
 * .tsc_scaling_ratio_frac_bits).  An unknown vendor is not scaled — mirroring a
 * ratio we cannot reproduce would make the two engines disagree, which is worse
 * than both running at host rate. */
static UINT32 kvm_tsc_frac_bits(void)
{
    unsigned a, b, c, d;
    if (!__get_cpuid(0, &a, &b, &c, &d)) return 0;
    if (b == 0x68747541u /* "Auth"enticAMD */ || b == 0x6f677948u /* "Hygo"nGenuine */) return 32;
    if (b == 0x756e6547u /* "Genu"ineIntel */) return 48;
    return 0;
}

static void kvm_gtsc_bind(kvm_vcpu_t *k)
{
    int    host = ioctl(k->vcpufd, KVM_GET_TSC_KHZ, 0);
    UINT32 want = cpu_clock()->mhz * 1000u;
    UINT32 frac = 0;
    if (host <= 0) {
        perror("KVM_GET_TSC_KHZ");
        host = (int)(tsc_per_us * 1000u);
    } else {
        UINT32 diff = (UINT32)host > want ? (UINT32)host - want : want - (UINT32)host;
        /* Inside KVM's tolerance (250 ppm) it keeps ratio 1 whatever we ask. */
        if (diff > (UINT32)host / 4000u && kvm_tsc_frac_bits() &&
            ioctl(g_kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_TSC_CONTROL) > 0) {
            if (ioctl(k->vcpufd, KVM_SET_TSC_KHZ, (unsigned long)want) == 0)
                frac = kvm_tsc_frac_bits();
            else
                perror("KVM_SET_TSC_KHZ (no hardware TSC scaling?)");
        }
    }
    gtsc_bind((UINT32)host, frac);

    struct kvm_device_attr a = { .group = KVM_VCPU_TSC_CTRL, .attr = KVM_VCPU_TSC_OFFSET };
    k->tsc_offset_attr = ioctl(k->vcpufd, KVM_HAS_DEVICE_ATTR, &a) == 0;
    if (!k->tsc_offset_attr)
        fprintf(stderr, "kvm: no KVM_VCPU_TSC_OFFSET — guest TSC offset goes in as an "
                        "MSR write (engines agree to within the write's latency)\n");
}

/* Before native entry: program the offset if it moved since the last entry (a
 * pause ended, the guest wrote MSR 0x10, power-on).  One ioctl per change. */
static void kvm_gtsc_sync(kvm_vcpu_t *k)
{
    UINT64 off;
    extern void gtsc_hv_realign(void);
    gtsc_hv_realign();      /* §turbo */
    if (!gtsc_offset_stale(&off)) return;
    if (k->tsc_offset_attr) {
        struct kvm_device_attr a = { .group = KVM_VCPU_TSC_CTRL, .attr = KVM_VCPU_TSC_OFFSET,
                                     .addr = (UINT64)(UINTN)&off };
        if (ioctl(k->vcpufd, KVM_SET_DEVICE_ATTR, &a) < 0) { perror("KVM_VCPU_TSC_OFFSET"); return; }
    } else if (!kvm_write_msr(k->pub, 0x10u, gtsc_read())) {
        fprintf(stderr, "kvm: guest TSC write (MSR 0x10) refused\n");
        return;
    }
    gtsc_offset_set();
}

static UINT32 kvm_get_exit_excp_err_code(vcpu_t *v)
{
    struct kvm_vcpu_events ev;
    if (ioctl(KV(v)->vcpufd, KVM_GET_VCPU_EVENTS, &ev) < 0) return 0;
    return ev.exception.error_code;
}

static void kvm_request_irq_window(vcpu_t *v) { KV(v)->run->request_interrupt_window = 1; }
static void kvm_clear_irq_window(vcpu_t *v)   { KV(v)->run->request_interrupt_window = 0; }

/* QEMU kvm_arch_pre_run parity: the authoritative "can the guest take an IRQ at
 * the next entry" — set by KVM at the last exit (accounts for IF, the STI/MOV-SS
 * interrupt shadow, and an in-flight pending interrupt). */
/* §emul-defer (12-03) — the previous exit was KVM_EXIT_MMIO: the next KVM_RUN first finishes KVM's in-kernel emulation
 * of that instruction (a rep string over MMIO is finished across many such exits without one guest entry).  A vector
 * queued by KVM_INTERRUPT meanwhile was MEASURED to vanish undelivered (Win98 SE · HV · AMD/SVM: V86 rep over VGA
 * A0000 · then #GP on IN 3CCh · «injected» 0 · no vectoring · no EOI → ISR0 stuck · disk IRQ14 blocked).  So do not
 * queue then — ask for the interrupt window instead; KVM reports it once the guest really runs. */
static BOOLEAN g_emul_pending;
static BOOLEAN kvm_irq_injectable(vcpu_t *v) { return KV(v)->run->ready_for_interrupt_injection != 0 && !g_emul_pending; }

/* ================================================================== */
/* VM execution                                                        */
/* ================================================================== */

/* The run loop's need_poll gate keys off THIS, not the surfaced exit reason: a
 * preempt signal (timer deadline / bsp_kick) was consumed during the last vmrun.
 * It is the precise "a host source forced us out of KVM_RUN" signal and covers
 * the case the surfaced exit reason loses — the deliver-retry loop below absorbs
 * the -EINTR and returns a later guest (non-INTR) exit.  Keying need_poll off
 * the exit reason there skipped the top poll(), so the wheel (which re-arms BOTH
 * one-shot timers) never ran → both timers left disarmed → the next KVM_RUN had
 * nothing to pull it out → permanent freeze.  Set/cleared per vmrun; read by the
 * run loop after vmrun (same thread, no race). */
volatile int g_preempt_consumed;

/* ================================================================== */
/* §hw-trap — HV 축 하드웨어 디버그 레지스터 (TRAP=hwatch·hrwatch·hexec)   */
/*                                                                     */
/* A JIT divergence can WRITE guest memory inside the VM fallback       */
/* window (jit-gap bail), where it is invisible to every software hook  */
/* (JIT 의 wwatch 는 JIT 쓰기 깔때기만 본다).  A KVM hardware debug      */
/* register (DR via KVM_SET_GUEST_DEBUG) traps the native access in the */
/* VM — the HV axis's own observation point.  슬롯은 DR0·DR1·DR3 (DR2 는 */
/* §leaf-bound).  스펙은 TRAP 이 준다 (옛 KVM_WATCH* 흡수):              */
/*   hwatch:<lin>[:<len>[:<N>]]  쓰기 · hrwatch:… 읽기+쓰기 · hexec:<lin>[:<N>] 실행 */
/* 적중마다 CS:IP + GPR + 값을 로그, 행동은 TRAP.  200 건 뒤 해제.       */
/* NOTE: a data watchpoint is trap-type — RIP is the instruction AFTER   */
/* the access; the writer is the instruction just before (disassemble).  */
/* ================================================================== */
#define HW_SLOTS    3
#define HW_HIT_CAP  200
static const int k_hw_dr[HW_SLOTS] = { 0, 1, 3 };
static trap_hw_t g_hw[HW_SLOTS];
static int       g_hw_n;
static long      g_watch_hits;
static BOOLEAN   g_watch_armed;

/* DR7 합성 — 슬롯마다 L 비트 · R/W · LEN (LEN 인코딩: 00=1 01=2 10=8 11=4). */
static UINT64 kvm_watch_dr7(void)
{
    UINT64 dr7 = 1ULL << 9;   /* GE — exact data-breakpoint reporting */
    for (int i = 0; i < g_hw_n; i++) {
        int d = k_hw_dr[i], len = g_hw[i].len;
        int lenc = len == 1 ? 0 : len == 2 ? 1 : len == 8 ? 2 : 3;
        dr7 |= 1ULL << (2 * d);                                   /* L<d> */
        dr7 |= (UINT64)(g_hw[i].rw & 3) << (16 + 4 * d);          /* R/W<d>: 00 실행 · 01 쓰기 · 11 읽기+쓰기 */
        if (g_hw[i].rw) dr7 |= (UINT64)lenc << (18 + 4 * d);      /* LEN<d> (실행은 00) */
    }
    return dr7;
}
static UINT64 kvm_watch_dr6_mask(void)
{
    UINT64 m = 0;
    for (int i = 0; i < g_hw_n; i++) m |= 1ULL << k_hw_dr[i];
    return m;
}

/* §leaf-bound — 커버리지 리프를 «정확히 그 한 명령» 으로 묶는다.
 *
 * 왜 필요한가: VM 왕복은 한 명령이 아니라 «다음 VMEXIT 까지» 다.  그 안에 INVLPG 나
 * 동값 MOV CR3 가 숨으면 게스트는 변환을 버렸는데 JIT 의 소프트 TLB 는 그대로 들고
 * 있다가 낡은 프레임을 내준다(Win95 1차 부팅 CONFIGMG 보호 오류의 기전).  묶으면
 * 무효화가 숨을 수 없어 소프트 TLB 를 버릴 이유 자체가 사라지고, 일부러 낡은 항목에
 * 기대는 게스트(SR/JemmEx)도 안 깨진다.
 *
 * ★수단은 «다음 명령 주소에 건 DR 실행 브레이크포인트» 다.  KVM 의 단일스텝
 * (KVM_GUESTDBG_SINGLESTEP)을 먼저 썼다가 물렸고, 그 이유를 남긴다 — 스파이크로
 * 직접 잰 것들(2026-08-19):
 *   · KVM 은 단일스텝을 **게스트 RFLAGS 의 TF** 로 구현한다.  유저스페이스 GET_REGS
 *     에는 가려지지만 **게스트에게는 보인다**(PUSHF 가 TF=1 을 읽는다).
 *   · 밟는 명령이 폴트를 내면 예외 프레임에 그 TF 가 실린다.  게스트가 나중에
 *     IRET 로 되살리면 우리 JIT 이 규정대로 #DB 를 물려 게스트가 죽는다 —
 *     실측 Win95 1차 부팅 「치명적인 오류 01」 블루스크린, 19회 중 1회.
 *   · 즉 TF 기반은 실패가 **조용하고**(메모리 이미지로 새어 나가) 한참 뒤 엉뚱한
 *     자리에서 터진다.  DR 은 실패해도 «BP 가 안 걸렸다» 로 그 자리에서 드러난다.
 *
 * DR 의 대가는 «다음 명령 주소를 미리 알아야 한다» — 제어를 옮기는 명령은 못 묶는다.
 * 그건 JIT 이 갭을 판정할 때 디코드로 **미리** 알 수 있고(run.c §leaf-bp), 못 묶는
 * 경우는 사후 검증이 보수적 경로로 보낸다.  실측상 실제 갭(fnsave·movzx)은 전부
 * 흘러내리는 명령이다. */
#define LEAF_CR2_TAG 0x00005A5A00000000ull   /* §leaf-pf — 정준 주소 (비트 47 = 0) */
static BOOLEAN g_leaf_role;            /* 이번 VM 창이 «커버리지 리프» 인가 */
static UINT64  g_leaf_bp_lin;          /* 다음 명령의 선형 주소 (0 = 묶지 않는다) */
static UINT64  g_leaf_bp_rip;          /* 그 명령의 RIP (도달 확인용) */
UINT64  g_vm_step_n;                   /* 리프 왕복 횟수 */
UINT64  g_vm_step_unbounded_n;         /* 그중 묶이지 않은 것 */
static BOOLEAN g_vm_step_bounded;      /* 직전 왕복이 «그 한 명령» 이었나 */

BOOLEAN kvm_last_step_bounded(void) { return g_vm_step_bounded; }
void kvm_leaf_bound_set(BOOLEAN on)
{
    static int en = -1;
    if (en < 0) { const char *e = getenv("KVM_LEAF_STEP"); en = (e && *e == '0') ? 0 : 1; }
    g_leaf_role = en ? on : FALSE;
}
/* run.c 가 갭을 판정할 때 부른다.  lin==0 이면 «이 갭은 못 묶는다». */
static UINT64 g_leaf_last_lin, g_leaf_last_rip;   /* §leaf-retry — vcpu.c 가 같은 BP 로 다시 밟는다 */
void kvm_leaf_bound_at(UINT64 lin, UINT64 rip)
{
    g_leaf_bp_lin = g_leaf_last_lin = lin; g_leaf_bp_rip = g_leaf_last_rip = rip;
}
void kvm_leaf_bound_again(void) { g_leaf_bp_lin = g_leaf_last_lin; g_leaf_bp_rip = g_leaf_last_rip; }

/* watch(DR)와 single-step 은 같은 ioctl 을 공유한다 — 한 곳에서 합성한다.
 * (예전 kvm_watch_set 은 control 을 통째로 덮어써서, 하나를 끄면 다른 하나도
 *  같이 꺼졌다.) */
/* 게스트 디버그가 아무것도 안 건 상태인가 (kvm_guest_debug_apply 가 control = 0 을 보낼 상태) */
static BOOLEAN kvm_split_jit_owner(void) { return g_split && !apic_bus_kernel(); }
static BOOLEAN kvm_gdbg_off(void) { return !g_watch_armed && !(g_leaf_role && g_leaf_bp_lin != 0) && !(g_boot_bp && !g_watch_armed)
                                           && !(kvm_split_jit_owner() && g_split_avic_block); }
static void kvm_guest_debug_apply(kvm_vcpu_t *k)
{
    struct kvm_guest_debug dbg;
    memset(&dbg, 0, sizeof dbg);
    UINT64 dr7 = 0;
    BOOLEAN bp = (g_leaf_role && g_leaf_bp_lin != 0);
    if (g_watch_armed) {
        for (int i = 0; i < g_hw_n; i++) dbg.arch.debugreg[k_hw_dr[i]] = g_hw[i].lin;
        dr7 |= kvm_watch_dr7();
    }
    if (bp) {
        /* DR2 = 실행 BP.  L2(비트4), R/W2=00(실행), LEN2=00.
         * ★코드 BP 는 fault 형이라 그 명령을 **실행하기 전에** 걸린다 = 갭은
         * 리타이어했고 다음 것은 아직인, 우리가 원하는 정확한 경계다. */
        dbg.arch.debugreg[2] = g_leaf_bp_lin;
        dr7 |= (1ull << 4) | (1ull << 9);        /* L2 + GE */
    }
    const BOOLEAN boot = g_boot_bp && !g_watch_armed;   /* §kpit-late — DR0 = 선형 0x7C00 실행 (TRAP 의 하드웨어 워치가 DR0 를 쓰면 양보) */
    if (boot) { dbg.arch.debugreg[0] = 0x7C00; dr7 |= 1ull | (1ull << 9); }
    if (g_watch_armed || bp || boot) {
        dbg.control = KVM_GUESTDBG_ENABLE | KVM_GUESTDBG_USE_HW_BP;
        dbg.arch.debugreg[7] = dr7;
    }
    /* §split-avic (12-13) — 우리가 LAPIC 을 쥔 동안 (JIT 엔진 · 그 리프) 은 APICv/AVIC 을 VM 전체에서 막는다.  켜져 있으면 KVM 이
     *   FEE00000 의 APIC 접근 페이지를 매핑해 HV 에서 돈 게스트의 TPR 접근을 exit 없이 삼킨다 (vCPU 의 APIC 이 하드웨어 끔이어도 —
     *   매핑 판단이 VM 단위).  BLOCKIRQ 는 KVM 의 APICv 금지 사유 하나이고 «디버그 중 인터럽트 주입 막음» 이다 — 리프는 원래
     *   인터럽트를 주입하지 않는다.  커널이 쥐면 (HV 엔진) 풀린다.  `SPLIT_AVIC_BLOCK=0` = 예전 (막지 않음). */
    if (kvm_split_jit_owner() && g_split_avic_block) dbg.control |= KVM_GUESTDBG_ENABLE | KVM_GUESTDBG_BLOCKIRQ;
    /* §gdbg-cache — 진입마다 같은 설정을 다시 보내지 않는다 (exit 당 ≈0.6 µs).  설정이 바뀌었거나 그 사이 상태를 밀어 넣었으면
     *   (SET_REGS/SREGS/DEBUGREGS — 예전 단일스텝 시절 SET_REGS 가 TF 를 지웠던 것처럼 커널 쪽 디버그 상태를 건드릴 수 있는 것) 보낸다.
     *   `HV_GDBG_CACHE=0` 이면 예전처럼 매번. */
    static struct kvm_guest_debug last;
    static BOOLEAN last_ok;
    if (g_gdbg_cache && last_ok && !k->state_pushed && memcmp(&dbg, &last, sizeof dbg) == 0) return;
    /* §sync-push — 꺼진 설정 (control 0) 을 이미 보냈으면 상태를 밀었어도 다시 보낼 것이 없다: SET_REGS/SREGS/DEBUGREGS 는
     *   커널의 게스트 디버그 설정을 켜지 않는다 (다시 무장이 필요한 것은 켜진 단일스텝·BP 뿐). */
    if (g_gdbg_cache && g_sync_push && last_ok && dbg.control == 0 && last.control == 0) { k->state_pushed = FALSE; return; }
    k->state_pushed = FALSE;
    if (ioctl(k->vcpufd, KVM_SET_GUEST_DEBUG, &dbg) < 0) {
        perror("KVM_SET_GUEST_DEBUG");
        last_ok = FALSE;
        return;
    }
    last = dbg; last_ok = TRUE;
}

static void kvm_watch_set(kvm_vcpu_t *k, BOOLEAN on)
{
    g_watch_armed = on;          /* 합성기가 읽는다 (호출자가 뒤에 또 세팅해도 무해) */
    kvm_guest_debug_apply(k);
}

static void kvm_watch_arm(kvm_vcpu_t *k)
{
    trap_hw_t all[8];
    int n = trap_hw_list(all, 8);
    if (!n) return;
    g_hw_n = n > HW_SLOTS ? HW_SLOTS : n;
    for (int i = 0; i < g_hw_n; i++) g_hw[i] = all[i];
    for (int i = HW_SLOTS; i < n; i++)
        serial_printf("[hw-trap] ★DR 자리가 없다 — 스펙 #%d (lin=%lx) 는 안 건다 (DR0·DR1·DR3 셋뿐, DR2 는 리프 묶기)\n",
                      all[i].idx, all[i].lin);
    kvm_watch_set(k, TRUE);
    for (int i = 0; i < g_hw_n; i++)
        serial_printf("[hw-trap] 무장: DR%d %a lin=%lx len=%u\n", k_hw_dr[i],
                      g_hw[i].rw == 0 ? "실행" : g_hw[i].rw == 1 ? "쓰기" : "읽기+쓰기",
                      g_hw[i].lin, (UINT64)g_hw[i].len);
}

/* Best-effort read of guest LINEAR memory (via KVM_TRANSLATE → managed slot).
 * Single-page only; returns FALSE if untranslatable / unmapped / page-crossing. */
static BOOLEAN kvm_watch_read_lin(kvm_vcpu_t *k, UINT64 lin, void *buf, int len)
{
    struct kvm_translation tr;
    memset(&tr, 0, sizeof tr);
    tr.linear_address = lin;
    if (ioctl(k->vcpufd, KVM_TRANSLATE, &tr) < 0 || !tr.valid) return FALSE;
    UINT64 gpa = tr.physical_address;
    UINT64 pn  = gpa / KVM_PAGE_SIZE;
    if (pn >= g_managed_pages || !g_pagemap[pn].hva) return FALSE;
    if ((gpa & (KVM_PAGE_SIZE - 1)) + (UINT64)len > KVM_PAGE_SIZE) return FALSE;
    memcpy(buf, (UINT8 *)g_pagemap[pn].hva + (gpa & (KVM_PAGE_SIZE - 1)), len);
    return TRUE;
}

/* §hv-ripsamp — HV 축의 게스트 실행 위치 표본 (노브 `HV_RIPSAMP=<파일>`): 시그널이 KVM_RUN 을 세울 때마다 (타이머 킥 — 초당
 *   수백~천 번) 한 줄 = 호스트 ms · rip · esp · rip 의 16 바이트 · 스택 48 칸.  «게스트가 CPU 를 다 쓰는데 어디서?» 를 볼 때 (B3).
 *   킥 자리에 치우친 표본이다 — 비율은 어림으로만. */
static FILE *g_rs_f;
static void rs_note(vcpu_t *v)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    if (!KV(v)->sync_ok) return;
    /* linear: a 16-bit guest's CS / SS bases are not 0 */
    struct kvm_sregs sr; if (ioctl(KV(v)->vcpufd, KVM_GET_SREGS, &sr) < 0) return;      /* (sync-regs carries the GPRs only) */
    const UINT32 ip = (UINT32)(sr.cs.base + KV(v)->run->s.regs.regs.rip), sp = (UINT32)(sr.ss.base + KV(v)->run->s.regs.regs.rsp);
    UINT8 c[16]; UINT32 st[48];
    fprintf(g_rs_f, "%lld %08x %08x ", (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000, ip, sp);
    if (!kvm_watch_read_lin(KV(v), ip, c, sizeof c)) memset(c, 0, sizeof c);
    for (int i = 0; i < 16; i++) fprintf(g_rs_f, "%02x", c[i]);
    const int nst = (int)((0x1000 - (sp & 0xFFF)) / 4 < 48 ? (0x1000 - (sp & 0xFFF)) / 4 : 48);
    if (nst && kvm_watch_read_lin(KV(v), sp, st, nst * 4)) for (int i = 0; i < nst; i++) fprintf(g_rs_f, " %x", st[i]);
    UINT64 it[1];                          /* NT: KUSER_SHARED_DATA.InterruptTime (100 ns) — 게스트 시계가 호스트보다 느린가 */
    if (kvm_watch_read_lin(KV(v), 0x7FFE0008u, it, 8)) fprintf(g_rs_f, " it=%llu", (unsigned long long)it[0]);
    fputc('\n', g_rs_f);
}

static void kvm_watch_report(vcpu_t *v)
{
    kvm_vcpu_t *k = KV(v);
    g_watch_hits++;
    kvm_pull_regs(k);                    /* refresh cached regs/sregs from kernel */
    struct kvm_regs  *r = &k->regs;
    struct kvm_sregs *s = &SR(k);
    UINT64 dr6 = k->run->debug.arch.dr6;
    BOOLEAN exec_hit = FALSE;
    serial_printf("[hw-trap] #%ld dr6=%lx CS:IP=%04x:%08lx CPL=%d  AX=%08lx BX=%08lx CX=%08lx DX=%08lx "
                  "SI=%08lx DI=%08lx BP=%08lx SP=%08lx fl=%08lx  DS=%04x(b=%08lx) SS=%04x(b=%08lx)\n",
        (UINT64)g_watch_hits, dr6, (UINT64)s->cs.selector, r->rip, (INT64)s->ss.dpl,
        r->rax & 0xFFFFFFFF, r->rbx & 0xFFFFFFFF, r->rcx & 0xFFFFFFFF, r->rdx & 0xFFFFFFFF,
        r->rsi & 0xFFFFFFFF, r->rdi & 0xFFFFFFFF, r->rbp & 0xFFFFFFFF, r->rsp & 0xFFFFFFFF,
        r->rflags & 0xFFFFFFFF, (UINT64)s->ds.selector, s->ds.base, (UINT64)s->ss.selector, s->ss.base);
    for (int i = 0; i < g_hw_n; i++) {
        if (!(dr6 & (1ULL << k_hw_dr[i]))) continue;
        if (g_hw[i].rw == 0) exec_hit = TRUE;
        else {
            UINT64 val = 0;
            if (kvm_watch_read_lin(k, g_hw[i].lin, &val, g_hw[i].len))
                serial_printf("[hw-trap]   DR%d [%lx] = %lx (%u B)\n", k_hw_dr[i], g_hw[i].lin, val, (UINT64)g_hw[i].len);
            else
                serial_printf("[hw-trap]   DR%d [%lx] = <untranslatable>\n", k_hw_dr[i], g_hw[i].lin);
        }
    }
    /* Real-CPU interruptibility at this exact instruction (VMX STI+MOV-SS / SVM shadow). */
    { struct kvm_vcpu_events ev; memset(&ev, 0, sizeof ev);
      if (ioctl(k->vcpufd, KVM_GET_VCPU_EVENTS, &ev) == 0)
          serial_printf("[hw-trap]   [hw-intr] shadow=%x ready_for_inj=%d IF=%d nmi.masked=%d intr.injected=%d\n",
                        (UINT64)ev.interrupt.shadow, (INT64)k->run->ready_for_interrupt_injection,
                        (INT64)((r->rflags >> 9) & 1), (INT64)ev.nmi.masked, (INT64)ev.interrupt.injected); }

    /* An exec (fault-type) breakpoint reports RIP *on* the trapping insn; set RF
     * so re-entry runs it once without re-trapping.  Data (trap-type) BPs need
     * nothing — RIP already advanced past the access. */
    if (exec_hit) {
        r->rflags |= (1ULL << 16);      /* RF */
        k->regs_dirty = TRUE;
        kvm_push_regs(k);
    }
    /* 행동은 TRAP — 로그 «뒤». */
    for (int i = 0; i < g_hw_n; i++)
        if (dr6 & (1ULL << k_hw_dr[i])) trap_hw_fire(g_hw[i].idx);
    if (g_watch_hits >= HW_HIT_CAP) {
        kvm_watch_set(k, FALSE);
        serial_printf("[hw-trap] 적중 %d 건 — 해제\n", (INT64)HW_HIT_CAP);
    }
}

/* §tlb-cross — JIT 쪽에서 일어난 아키텍처적 TLB 무효화를 KVM 의 TLB 로 넘긴다.
 *
 * 하이브리드에는 TLB 가 «둘» 있다: JIT 의 소프트 TLB(mmu.c)와 KVM 이 VPID 로
 * 태그해 들고 있는 진짜 하드웨어 TLB.  게스트가 INVLPG 나 MOV CR3 를 JIT 안에서
 * 실행하면 tlb_flush_all() 이 소프트 TLB 만 비운다 — KVM 은 그 사건을 볼 길이
 * 없고(둘 다 VM 종료를 안 만든다), 같은 값의 CR3 재적재는 KVM_SET_SREGS 로 밀어도
 * 커널이 «안 바뀌었다» 로 읽어 아무것도 안 한다.  그래서 다음 VM 왕복에서 게스트가
 * 버린 변환이 그대로 살아 있고, 그 낡은 프레임으로 읽는다.
 *
 * 실측 2026-08-19 (Win95 1차 부팅 CONFIGMG 보호 오류): CONFIGMG 의 devnode 트리
 * 워커가 노드 `c10db1f8` 의 자식/형제 필드를 읽었는데, 정답 프레임 0x45a000 대신
 * **0x416000** 의 같은 오프셋 값(0xb48/0xcd0)을 받았다.  그 쓰레기를 노드 포인터로
 * 따라가다 `ff2e015c` 에서 링0 #PF → 보호 오류 화면.  값이 결정적인데 실패율이
 * 20 % 인 이유가 이것이다 — 낡은 TLB 항목이 그 시점까지 살아남는지가 확률이다.
 * (소프트 TLB 는 무죄였다: `JIT_NOTLB=1` 로 우회해도 같은 서명으로 실패한다.)
 *
 * ★KVM 은 「TLB 를 비워라」라는 유저스페이스 ioctl 을 주지 않는다.  KVM_SET_SREGS
 * 는 cr0/cr3/cr4/efer 중 **값이 달라진 것이 있을 때만** kvm_mmu_reset_context() 를
 * 돌리므로, CR4.PGE 를 한 번 뒤집어 밀고 곧바로 제 값을 다시 민다.  게스트는 그
 * 중간 상태로 한 명령도 돌지 않는다(둘 다 KVM_RUN 전에 끝난다).
 *
 * 반대 방향(VM 버스트 안의 INVLPG/동값 CR3 가 소프트 TLB 를 낡게 두는 것)은 §leaf-bound 가
 * 닫는다 — 커버리지 리프를 그 한 명령으로 묶어 무효화가 숨을 데를 없애므로, 묶였으면
 * 소프트 TLB 를 버리지 않고(게스트가 일부러 남긴 낡은 항목 — SR/JemmEx — 도 산다), 못 묶였을
 * 때만 보수적으로 비운다 (run.c §tlb-vmflush · kvm_last_step_bounded). */
extern UINT64 g_tlb_flush_gen;          /* jit/mmu.c — 아키텍처적 무효화 세대 */
UINT64 g_kvm_tlb_cross;                 /* 실제로 넘긴 횟수 (계측용) */
extern void bsp_kick(void);
static void *tlbf_kick_thread(void *arg)   /* HV_TLB_FLUSH_US — 커널 PIT · PIC 면 exit 가 67 ms 씩 없다: 같은 주기로 vCPU 를 걷어내 비우기가 제때 돌게 */
{
    long us = (long)(UINTN)arg;
    struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };
    for (;;) { nanosleep(&ts, NULL); bsp_kick(); }
    return NULL;
}
static void kvm_tlb_cross(kvm_vcpu_t *k)
{
    static UINT64 seen;
    if (g_kvm_dead) return;
    /* HV_TLB_FLUSH_US=N (12-12 · 조사용 · Win98 그림판 HV 오류 «낡은 TLB» 가름) — N µs 가 지난 뒤 첫 진입에서 게스트 TLB 를 통째로 비운다.  기본 끔. */
    static INT64 per = -1; static UINT64 last, nper;
    if (per < 0) { const char *e = getenv("HV_TLB_FLUSH_US"); per = e ? (INT64)strtoull(e, NULL, 0) : 0;
                   if (per) { serial_printf("[kvm] HV_TLB_FLUSH_US=%ld — 주기 TLB 비우기 (+ 같은 주기 vCPU 걷어내기)\n", per);
                              pthread_t th; pthread_create(&th, NULL, tlbf_kick_thread, (void *)(UINTN)per); pthread_detach(th); } }
    BOOLEAN periodic = FALSE;
    if (per > 0) {
        UINT64 now = tsc_now();
        if (tsc_to_us(now - last) >= (UINT64)per) {
            last = now; periodic = TRUE;
            if (!(++nper & 0xFFFFF)) serial_printf("[kvm] 주기 TLB 비우기 %lu 번\n", nper);
        }
    }
    {   static int ko = -1; if (ko < 0) { const char *e = getenv("HV_KICK_ONLY"); ko = e && *e == '1'; if (ko) serial_printf("[kvm] HV_KICK_ONLY=1 — 걷어내기만 (비우기 안 함 · 대조)\n"); }
        if (ko) periodic = FALSE; }   /* HV_KICK_ONLY=1 — HV_TLB_FLUSH_US 의 걷어내기만 남기는 대조 */
    if (g_tlb_flush_gen == seen && !periodic) return;
    seen = g_tlb_flush_gen;
    struct kvm_sregs s = SR(k);
    s.apic_base = kvm_model_apic_base(s.apic_base);   /* push 와 같은 규칙 */
    kvm_split_cr8(k, &s);
    s.cr4 ^= (1ull << 7);               /* CR4.PGE — 커널이 «바뀌었다» 로 보게 */
    k->sync_ok = FALSE; k->state_pushed = TRUE;   /* §sync-regs · §gdbg-cache */
    if (ioctl(k->vcpufd, KVM_SET_SREGS, &s) < 0) { kvm_note_dead("KVM_SET_SREGS(tlb-cross)"); return; }
    k->sregs_dirty = TRUE;              /* 뒤따르는 push 가 제 값을 되돌려 놓는다 */
    g_kvm_tlb_cross++;
}

/* ================================================================== */
/* §simd-mmio — MMX/SSE data moves on a trapped page (KVM can't emulate) */
/* ================================================================== */
static void kvm_fxsave_get(kvm_vcpu_t *k, UINT8 *fx512);
static void kvm_fxsave_set(kvm_vcpu_t *k, const UINT8 *fx512);
static UINT64 g_simd_mmio_n, g_simd_mmio_fail, g_simd_ud_n;

/* Linear → physical through KVM, then RAM straight or the device entry (simd_mmio_piece). */
static BOOLEAN simd_mem(void *ctx, UINT32 lin, UINT8 *buf, UINT32 n, BOOLEAN wr)
{
    kvm_vcpu_t *k = (kvm_vcpu_t *)ctx;
    while (n) {
        UINT32 room = KVM_PAGE_SIZE - (lin & (KVM_PAGE_SIZE - 1)), c = n < room ? n : room;
        struct kvm_translation tr;
        memset(&tr, 0, sizeof tr);
        tr.linear_address = lin;
        if (ioctl(k->vcpufd, KVM_TRANSLATE, &tr) < 0 || !tr.valid) return FALSE;
        UINT64 gpa = tr.physical_address, pn = gpa / KVM_PAGE_SIZE;
        UINT8 *h = (pn < g_managed_pages && g_pagemap[pn].kind == PG_RAM && g_pagemap[pn].hva)
                 ? (UINT8 *)g_pagemap[pn].hva + (gpa & (KVM_PAGE_SIZE - 1)) : NULL;
        simd_mmio_piece(gpa, h, buf, c, wr);
        lin += c; buf += c; n -= c;
    }
    return TRUE;
}

/* The bytes and the state from KVM → guest/cpu/x86/simd_mmio.c (decode · class · the native stub — shared with WHPX).
 * FALSE = not ours: the caller prints the kernel's post-mortem and the run ends as before. */
static BOOLEAN kvm_simd_mmio(kvm_vcpu_t *k)
{
    struct kvm_regs  *r = &k->regs;
    struct kvm_sregs *sr = &SR(k);
    UINT8 ib[16]; UINT32 il = 0;
    const UINT8 *idata = (const UINT8 *)&k->run->internal.data[1];
    if (k->run->internal.ndata >= 3 && (k->run->internal.data[0] & 1) && idata[0]) {
        il = idata[0] > 15 ? 15 : idata[0];
        memcpy(ib, idata + 1, il);
    }
    if (il < 15) {                                   /* kernel gave fewer bytes — read the rest ourselves */
        UINT32 base = (UINT32)(sr->cs.base + r->rip);
        for (; il < 15; il++) if (!kvm_watch_read_lin(k, base + il, &ib[il], 1)) break;
    }
    simd_mmio_in_t in = { .ib = ib, .il = il,
        .gpr = { r->rax, r->rcx, r->rdx, r->rbx, r->rsp, r->rbp, r->rsi, r->rdi },
        .rip = r->rip, .rflags = r->rflags, .cr0 = sr->cr0, .cs_db = sr->cs.db != 0 };
    const struct kvm_segment *sg[6] = { &sr->es, &sr->cs, &sr->ss, &sr->ds, &sr->fs, &sr->gs };
    for (int s = 0; s < 6; s++) { in.seg_base[s] = sg[s]->base; in.seg_sel[s] = sg[s]->selector; }
    static UINT8 gfx[512] __attribute__((aligned(16)));
    kvm_fxsave_get(k, gfx);
    simd_mmio_out_t o;
    if (!simd_mmio_exec(&in, gfx, simd_mem, k, &o)) {
        if (g_simd_mmio_fail++ < 8) {
            serial_printf("[kvm] §simd-mmio: 못 함 — 바이트");
            for (UINT32 j = 0; j < il && j < 15; j++) serial_printf(" %02x", (UINT64)ib[j]);
            serial_printf("\n");
        }
        return FALSE;
    }
    kvm_fxsave_set(k, gfx);
    r->rip = o.new_rip;
    k->regs_dirty = TRUE;
    /* §simd-ud — KVM's emulation-failure path QUEUES #UD before it surfaces INTERNAL_ERROR at CPL 0
     * (x86.c handle_emulation_failure: kvm_queue_exception(UD) · then the exit).  We did the instruction,
     * so that #UD is stale.  Without KVM_CAP_EXCEPTION_PAYLOAD, KVM_GET_VCPU_EVENTS reports a pending
     * exception as injected=1: kvm_get_event then shows it to the JIT (HYBRID: a yield to an HV step at
     * every such access — 2 000 «[jit-yield] eventinj-nonextint vec=6» lines a second, XP 3D FlowerBox,
     * 12-01) and any read-modify-write KVM_SET_VCPU_EVENTS would make it a real #UD in the guest. */
    {
        struct kvm_vcpu_events ev;
        if (ioctl(k->vcpufd, KVM_GET_VCPU_EVENTS, &ev) == 0 && ev.exception.injected && ev.exception.nr == 6) {
            ev.exception.injected = 0;
            ev.exception.nr = 0; ev.exception.has_error_code = 0; ev.exception.error_code = 0;
            k->sync_ok = FALSE;   /* §sync-regs */
            if (ioctl(k->vcpufd, KVM_SET_VCPU_EVENTS, &ev) < 0) perror("KVM_SET_VCPU_EVENTS (§simd-ud)");
            else if (g_simd_ud_n++ < 3) serial_printf("[kvm] §simd-ud: KVM 이 큐에 넣은 #UD 지움 (#%lu)\n", g_simd_ud_n);
        }
    }
    if (g_simd_mmio_n++ < 6) {
        serial_printf("[kvm] §simd-mmio: %s %u B lin %x · 바이트", o.dir == 2 ? "쓰기" : "읽기", (UINT64)o.sz, (UINT64)o.lin);
        for (UINT32 j = 0; j < o.len; j++) serial_printf(" %02x", (UINT64)ib[j]);
        serial_printf(" (KVM 이 못 하는 x87/MMX/SSE 메모리 명령 — 우리가 함 · #%lu)\n", g_simd_mmio_n);
    }
    return TRUE;
}

static void kvm_vmrun(vcpu_t *v)
{
    kvm_vcpu_t *k = KV(v);
    kvm_a20_sync();                          /* §a20-hma */
    if (g_slots_dirty) {                     /* apply pending perm/backing changes */
        UINT64 st0_ = g_hyb_meter ? tsc_rdtsc() : 0;
        kvm_rebuild_slots();
        if (st0_) hyb_meter_note_slots(tsc_rdtsc() - st0_);   /* §hyb-meter — 슬롯 다시 짜기 (A20 · 은행 창 · 덫) */
    }
    if (g_region_dirty) kvm_apply_region();

    kvm_tlb_cross(k);                       /* §tlb-cross — 먼저: push 가 제 값을 되돌린다 */
    /* ★§leaf-pf (12-16) — 잎이 #PF 를 냈나.  그 명령이 폴트하면 게스트의 처리기가 «통째로» 하드웨어에서 돌고 (PTE 를 바꾸고 INVLPG 까지)
     *   IRET 뒤 다시 실행돼 같은 BP 에 걸린다 — RIP 와 BP 만 보면 «그 한 명령» 과 똑같다.  그러면 소프트 TLB 가 옛 프레임을 계속
     *   내준다 (Debian 에서 MOVNTI 의 CoW 첫 저장이 사라져 보였다).  #PF 는 늘 CR2 를 쓰고 32 비트 게스트의 선형 주소는 상위 32 비트가 0
     *   이므로, 상위에 표를 달아 두고 사라졌는지 본다.  하위는 제 값이라 게스트가 읽어도 같다. */
    const BOOLEAN leaf_pf_watch = g_leaf_role && g_leaf_bp_lin != 0;
    if (leaf_pf_watch) { SR(k).cr2 = (UINT32)SR(k).cr2 | LEAF_CR2_TAG; k->sregs_dirty = TRUE; }
    if (__builtin_expect(g_kpit_win, 0) && vcpu_cpu() == VCPU_CPU_HV_ONLY) {   /* §kpit-win — paging on and the IDT up in kernel space */
        static UINT64 next; const UINT64 t = tsc_rdtsc();
        if (t >= next) {
            next = t + 20000u * (UINT64)tsc_per_us;
            const UINT32 cr0 = (UINT32)SR(k).cr0, ib = (UINT32)SR(k).idt.base;
            if ((cr0 & 0x80000001u) == 0x80000001u && ib >= 0x80000000u && ib < 0xF0000000u) {
                g_kpit_win = FALSE; g_kpit_promote = TRUE; g_kpit_why = "보호 모드 OS (§kpit-win)";
                serial_printf("[kirq] §kpit-win — 보호 모드 OS (CR0 %x · IDT %x)\n", (UINT64)cr0, (UINT64)ib);
            } else if (g_boot_passed && !hyb_hybrid_on()) {       /* live HYBRID → HV_ONLY: no more handoffs (after POST — its 8254 test needs ours) */
                g_kpit_win = FALSE; g_kpit_promote = TRUE; g_kpit_why = "실행 중 HV_ONLY 로 바꿈 (§kpit-win)";
            }
        }
    }
    kvm_push_regs(k);                       /* flush dirty cache -> kernel */
    if (g_split && !apic_bus_kernel() && vcpu_cpu() == VCPU_CPU_HV_ONLY)   /* §split-irqchip — HV 엔진이면 커널이 쥔다 (JIT 의 리프 스텝은 아님) */
        apic_bus_set_kernel(TRUE);                                        /* push «뒤» (SET_SREGS 의 cr8 이 TPR 을 덮는다) */
    if (g_split) apic_bus_hc_sync();                                       /* §vapic-hc — ROM 의 폴 = 하이퍼콜 (스냅샷 저장 뒤 다시) */
    if (g_kpit_promote) {                                                  /* §kpit-late — 부트 섹터: KVM PIT 를 만들고 8254 를 넘긴다 */
        g_kpit_promote = FALSE;
        if (kirq_kernel()) kirq_set_kernel(FALSE);                         /* 우리 것으로 모은 뒤 (8259 도) 아래에서 둘 다 커널로 */
        struct kvm_pit_config pc; memset(&pc, 0, sizeof pc);
        if (ioctl(g_vm_fd, KVM_CREATE_PIT2, &pc) < 0) perror("kvm: KVM_CREATE_PIT2 (§kpit-late)");
        else { g_kpit = TRUE; serial_printf("[kirq] §kpit-late — %a: 8254 → KVM 커널 PIT\n", g_kpit_why); kvm_kpit_reinject_knob(); }
    }
    if (g_kirq && !kirq_kernel() && vcpu_cpu() == VCPU_CPU_HV_ONLY)         /* §kirq — HV 엔진이면 커널이 8259 · 8254 를 쥔다 */
        kirq_set_kernel(TRUE);
    /* §leaf-singlestep — ★반드시 push «뒤».  KVM 은 단일스텝을 게스트 RFLAGS 의 TF
     * 로 구현하므로 KVM_SET_REGS 가 그것을 지운다(스파이크로 확인).  push 가 매번
     * rflags 를 다시 쓰므로 진입마다 다시 무장한다. */
    kvm_guest_debug_apply(k);
    int dbg_exits = 0, other_exits = 0;
    UINT64 rip_pre = k->regs.rip;      /* push 직후 = 커널 상태와 일치 */

    /* Prompt-delivery retry (a latency optimization — correctness comes from the
     * deferred ACK below).  A queued KVM_INTERRUPT is injected into the guest
     * only at a VM entry, but the §2.4 preempt signal (timer wheel / bsp_kick)
     * makes KVM_RUN return -EINTR *before* that injection; under a keyboard+PIT
     * storm those signals arrive back-to-back, so the IRQ could otherwise wait
     * many loop round-trips.  On an -EINTR that did NOT deliver the queued IRQ
     * the guest made no progress, so just retry the entry (after draining the
     * preempt) until KVM injects it.  Gated on IF=1 (else genuinely undeliverable
     * now — request_interrupt_window surfaces it) and bounded so a signal storm
     * can't spin forever.  With nothing queued, the preempt behaves as before. */
    int retries = 0;
    int preempt_seen = 0;   /* a preempt -EINTR was seen this vmrun (drives g_preempt_consumed) */
    kvm_gtsc_sync(k);       /* §guest-tsc — the CPU's counter must equal the JIT's */
    for (;;) {
        UINT64 hm_t0_ = g_hyb_meter ? tsc_rdtsc() : 0;                  /* §hyb-meter */
        lapic_irqlog('K', (int)(((k->regs.rflags >> 9) & 1) | (k->run->request_interrupt_window << 1) | ((g_deliver_track_vec >= 0) << 2)),
                     (int)(UINT32)k->regs.rip);
        int    rc_    = ioctl(k->vcpufd, KVM_RUN, 0);
        /* §run-errno — the coalesced drain below runs device handlers (file I/O · logging) that may
         * overwrite errno; an -EINTR read back after it came out as a fatal KVM_RUN failure (12-15:
         * «KVM_RUN failed: No such file or directory» from a handler's failed access()). */
        const int err_ = rc_ < 0 ? errno : 0;
        lapic_irqlog('k', rc_ < 0 ? -err_ : (int)k->run->exit_reason, (int)(k->run->if_flag | (k->run->ready_for_interrupt_injection << 1)));
        if (g_dirty_log) g_dl_ran = TRUE;   /* §dl-stage */
        if (hm_t0_) {
            UINT64 d_ = tsc_rdtsc() - hm_t0_;
            /* §split-irqchip — HLT 가 커널 안에서 잔다: KVM_RUN 시간 중 그 몫을 «쉼» 으로 (긴 진입에서만 통계를 읽는다 · 누적 차이라 놓친 짧은 쉼도 다음에 든다) */
            if ((g_split || g_kirq) && d_ > 20u * (UINT64)tsc_per_us) {
                static UINT64 h0 = ~0ull;
                UINT64 h = kvm_backend_halt_ns();
                if (h0 == ~0ull) h0 = h;
                UINT64 dh = (h - h0) * (UINT64)tsc_per_us / 1000u; h0 = h;
                if (dh > d_) dh = d_;
                if (dh) { hyb_meter_add_halt(dh); d_ -= dh; }
            }
            hyb_meter_add_run(d_);
        }
        /* §sync-regs — 커널은 KVM_RUN 의 끝 (exit 든 -EINTR 든) 에서 run->s.regs 를 채운다.  다른 실패는 ioctl 로. */
        k->sync_ok = g_sync_regs && (rc_ >= 0 || err_ == EINTR);
        if (g_cm_ring) {                          /* §hv-coalesce — 이 exit 를 보기 «전» 에 쌓인 쓰기부터 */
            if (hm_t0_) { UINT64 d0_ = tsc_rdtsc(); kvm_coalesced_drain(v); hyb_meter_add_hdl(tsc_rdtsc() - d0_); }   /* §fx-share — 장치 일 = 공유분 */
            else kvm_coalesced_drain(v);
        }
        if (g_kd_period && rc_ >= 0) kd_note_exit(k->run);   /* §kstat-dump */
        if (g_rs_f && rc_ < 0 && err_ == EINTR) rs_note(v);   /* §hv-ripsamp */
        if (rc_ < 0) {
            if (err_ == EINTR) {
                /* Signal interrupted the run before any guest exit.  Force the
                 * exit reason to INTR (KVM may leave a STALE reason; re-handling
                 * it — e.g. a KVM_EXIT_IO on stale io fields — corrupts the
                 * guest) and drain the preempt so it does not re-EINTR forever. */
                k->run->exit_reason = KVM_EXIT_INTR;
                timer_hw_consume_preempt();
                preempt_seen++;
            } else {
                /* Unrecoverable.  Surface it as an unknown exit so the
                 * dispatcher's fatal path tears the run down instead of
                 * re-entering forever. */
                errno = err_;
                kvm_note_dead("KVM_RUN");
                k->run->exit_reason = KVM_EXIT_UNKNOWN;
                break;
            }
        }

        if (g_deliver_track_vec >= 0 && k->run->exit_reason == KVM_EXIT_INTR
            && (vcpu_rflags(v) & (1ULL << 9)) && retries < 64) {
            struct kvm_vcpu_events ev;
            memset(&ev, 0, sizeof ev);
            /* §split-irqchip — KVM_INTERRUPT 는 pending_external_vector 에 있다가 진입에서 injected 로 간다 (EVENTS 에 안 보임).
             *   신호가 진입 «전» 이면 둘 다 0 — 한 번은 그냥 다시 들어간다 (진입하면 injected 로 넘어가 아래가 판정). */
            if (g_split && retries == 0) { retries++; continue; }
            if (ioctl(k->vcpufd, KVM_GET_VCPU_EVENTS, &ev) == 0 && ev.interrupt.injected) {
                if (debug_class_is_on(DBG_CLS_KDELIV)) {   /* DBG_CLASSES=KDELIV */
                    static unsigned ndef;
                    if (ndef++ < 40)
                        debug_printf(DBG_CLS_KDELIV, "[deferred] vec=0x%x retry=%d exit=INTR ready=%d "
                                     "req_win=%d if=%d shadow=0x%x\n",
                                     (UINT64)g_deliver_track_vec, (INT64)retries,
                                     (UINT64)k->run->ready_for_interrupt_injection,
                                     (UINT64)k->run->request_interrupt_window,
                                     (UINT64)((vcpu_rflags(v) >> 9) & 1), (UINT64)ev.interrupt.shadow);
                }
                retries++;
                continue;               /* not delivered yet — retry the entry */
            }
        }

        /* KVM_EXIT_DEBUG 는 이제 둘을 실어 온다 — DR 브레이크포인트(watch)와
         * 단일스텝 트랩.  DR6 로 가른다: 비트 0-3 = BP 히트, 비트 14 = BS(단일스텝).
         * 둘 다 무장된 채로 스텝 트랩을 watch 히트로 오인하면 «계속» 해 버려서
         * 묶임이 조용히 깨진다. */
        if (k->run->exit_reason == KVM_EXIT_DEBUG) {
            UINT64 dr6 = k->run->debug.arch.dr6;
            /* ★무장한 슬롯 비트만 — 0xF 로 보면 DR2(리프 묶기) 적중을 워치로 오인해 묶기가 조용히 깨진다 */
            if (g_watch_armed && (dr6 & kvm_watch_dr6_mask())) { other_exits++; kvm_watch_report(v); continue; }
            if (g_boot_bp && (dr6 & 1ull)) {             /* §kpit-late — 부트 섹터 첫 명령 «전» (실행 BP 는 fault 형) */
                kvm_boot_sector_seen();
                k->run->exit_reason = KVM_EXIT_INTR;      /* 우리 표시일 뿐 — 무해한 종료로 · 다음 진입 머리에서 넘긴다 */
                break;
            }
            if (dr6 & (1ull << 2)) {
                dbg_exits++;                         /* DR2 — 다음 명령 «전» 에 걸렸다 */
                /* ★이 BP 는 «게스트 사건» 이 아니다 — 우리가 건 경계 표시일 뿐이다.
                 * 그대로 올려 보내면 디스패처가 모르는 종료(raw=4)로 받아 실행을
                 * 접는다(실측: Win95 부팅이 첫 FNSAVE 갭에서 즉사).  EINTR 경로와
                 * 같은 방식으로 무해한 종료로 바꿔서 올린다. */
                k->run->exit_reason = KVM_EXIT_INTR;
            } else other_exits++;
            break;
        }
        if (k->run->exit_reason == KVM_EXIT_IOAPIC_EOI) {   /* §split-irqchip — 레벨 벡터의 EOI (커널 LAPIC) → 우리 IOAPIC */
            ioapic_eoi(k->run->eoi.vector);
            continue;
        }
        other_exits++;
        break;
    }
    /* §leaf-bounded — «정확히 한 명령» 이었는지 사후에 판정한다.  단일스텝이 어떤
     * 이색 상황에서 안 먹어도(폴트·선점·IO 중간 종료) 여기서 아니라고 말할 수만
     * 있으면 되고, 그러면 호출자가 보수적으로 소프트 TLB 를 비운다. */

    /* Tell the run loop whether a preempt was consumed this vmrun, so its
     * need_poll gate drains the host set + re-arms the wheel regardless of the
     * surfaced exit reason (see the g_preempt_consumed comment above). */
    g_preempt_consumed = (preempt_seen != 0);
    g_emul_pending = k->run->exit_reason == KVM_EXIT_MMIO;   /* §emul-defer */

    kvm_pull_regs(k);                       /* refill cache from kernel */
    BOOLEAN leaf_pf = FALSE;
    if (leaf_pf_watch && !g_kvm_dead) {     /* §leaf-pf */
        const UINT64 cr2 = SR(k).cr2;
        leaf_pf = (cr2 & ~0xFFFFFFFFull) != LEAF_CR2_TAG;
        if (!leaf_pf) { SR(k).cr2 = (UINT32)cr2; k->sregs_dirty = TRUE; }
    }

    /* §simd-mmio — KVM's instruction emulator has no MMX/SSE «movd · movq · movntq …» (it
     * does a handful of SSE moves, not these), so a guest that moves MMX/XMM data to or
     * from a trapped MMIO page gets the run killed with INTERNAL_ERROR/EMULATION.
     * MEASURED 2026-11-30: XP's 3D FlowerBox on Voodoo3 (OpenGL ICD) reads the tiled LFB
     * aperture with `movd mm0,[edi]` — HV and HYBRID died on the spot, JIT went on.  We do
     * the access ourselves (same device entry as a kernel-decoded MMIO exit), advance RIP
     * and surface a harmless exit. */
    if (k->run->exit_reason == KVM_EXIT_INTERNAL_ERROR
        && k->run->internal.suberror == KVM_INTERNAL_ERROR_EMULATION) {
        const UINT64 sm0_ = g_hyb_meter ? tsc_rdtsc() : 0;
        const BOOLEAN sm_ok_ = kvm_simd_mmio(k);
        if (sm0_) hyb_meter_note_simd(tsc_rdtsc() - sm0_);               /* §simd-cost */
        if (sm_ok_) k->run->exit_reason = KVM_EXIT_INTR;
        else if ((SR(k).cr0 & 1) && ((k->regs.rflags & (1u << 17)) || (SR(k).cs.selector & 3))) {   /* CPL>0 · V86 included */
            /* §simd-cpl3 — with KVM_CAP_EXIT_ON_EMULATION_FAILURE the kernel no longer turns a CPL>0 failure into
             * a guest #UD by itself; one we cannot do either gets that #UD here — the guest sees what it saw before. */
            struct kvm_vcpu_events ev;
            memset(&ev, 0, sizeof ev);
            if (ioctl(k->vcpufd, KVM_GET_VCPU_EVENTS, &ev) == 0) {
                ev.exception.injected = 1; ev.exception.nr = 6;
                ev.exception.has_error_code = 0; ev.exception.error_code = 0;
                k->sync_ok = FALSE;   /* §sync-regs */
                if (ioctl(k->vcpufd, KVM_SET_VCPU_EVENTS, &ev) < 0) perror("KVM_SET_VCPU_EVENTS (§simd-cpl3)");
            }
            k->run->exit_reason = KVM_EXIT_INTR;
        }
    }
    /* KVM_EXIT_INTERNAL_ERROR carries the only account of WHY the kernel gave
     * up (suberror + up to 16 data words; EMULATION additionally hands back the
     * instruction bytes it choked on).  The generic dispatcher maps this exit to
     * VM_EXIT_UNKNOWN and prints the architectural post-mortem, which describes
     * the guest but says nothing about the kernel's complaint — so decode it
     * here, at the only place the kvm_run page is in scope.  Without this the
     * exit reads as a bare `[EXIT] raw=11`, whose HEX 11 is easy to misread as
     * the decimal-11 exit (SET_TPR); it is 17. */
    if (k->run->exit_reason == KVM_EXIT_INTERNAL_ERROR) {   /* (still — §simd-mmio did not take it) */
        static const char *sub[] = { "?", "EMULATION", "SIMUL_EX", "DELIVERY_EV", "UNEXPECTED_EXIT" };
        UINT32 se = k->run->internal.suberror;
        fprintf(stderr, "[KVM] INTERNAL_ERROR suberror=%u (%s) ndata=%u",
                se, se < sizeof sub / sizeof sub[0] ? sub[se] : "?",
                k->run->internal.ndata);
        for (UINT32 i = 0; i < k->run->internal.ndata && i < 16; i++)
            fprintf(stderr, " [%u]=%llx", i, (unsigned long long)k->run->internal.data[i]);
        fprintf(stderr, "\n");
        /* An EMULATION failure is almost always "the kernel took this access as
         * MMIO and could not emulate the instruction" — for an instruction
         * FETCH it never can.  The kernel's word for the address is data[3]
         * (SVM exit_info_2 / VMX guest-physical); pair it with OUR view of that
         * page, because the whole question is why our mapping made the kernel
         * treat it as MMIO in the first place. */
        if (se == 1 && k->run->internal.ndata > 3) {
            UINT64 gpa = k->run->internal.data[3];
            UINT64 pn  = gpa / KVM_PAGE_SIZE;
            static const char *kn[] = { "TRAP", "RO", "RAM" };
            fprintf(stderr, "[KVM]   gpa=%llx kind=%s perm=%c%c%c mmio_region=%d\n",
                    (unsigned long long)gpa,
                    (pn < g_managed_pages && g_pagemap) ? kn[g_pagemap[pn].kind] : "?",
                    (pn < g_guest_num_pages && guest_pages_perm && (guest_pages_perm[pn] & GUEST_PERM_R)) ? 'R' : '-',
                    (pn < g_guest_num_pages && guest_pages_perm && (guest_pages_perm[pn] & GUEST_PERM_W)) ? 'W' : '-',
                    (pn < g_guest_num_pages && guest_pages_perm && (guest_pages_perm[pn] & GUEST_PERM_X)) ? 'X' : '-',
                    mmio_region_index(gpa));
            serial_printf("[KVM] INTERNAL_ERROR suberror=%u gpa=%x\n", (UINT64)se, gpa);     /* HOSTLOG.TXT — bare metal has no stderr */
        } else serial_printf("[KVM] INTERNAL_ERROR suberror=%u\n", (UINT64)se);
    }


    g_vm_step_n++;
    /* §leaf-bounded — «그 한 명령만 돌았나» 를 사후에 판정한다.  묶기가 어떤 이색
     * 상황에서 안 먹어도(폴트로 BP 미도달·선점·IO 중간 종료·못 묶는 갭) 여기서
     * 아니라고 말할 수만 있으면 되고, 그러면 호출자가 보수적으로 소프트 TLB 를
     * 비운다.  정합성이 «묶기가 늘 성공한다» 에 의존하지 않는 것이 요점이다. */
    BOOLEAN want_bound = (g_leaf_role && g_leaf_bp_lin != 0);
    /* «BP 에 걸렸다» 뿐 아니라 «아무것도 안 돌았다» 도 묶인 것이다 — 선점으로 진입이
     * 무산된 회차(exit=INTR, RIP 불변)에는 무효화가 있을 수 없다.  이걸 안 세면 실측
     * 리프 20여 회 중 2~4 회가 이유 없이 보수적 flush 를 탄다. */
    BOOLEAN nothing_ran = (dbg_exits == 0 && k->regs.rip == rip_pre);
    g_vm_step_bounded = (want_bound && !leaf_pf
                         && ((dbg_exits == 1 && other_exits == 0
                              && k->regs.rip == g_leaf_bp_rip)
                             || nothing_ran));
    g_leaf_bp_lin = 0;                       /* one-shot — 다음 갭이 다시 건다 */
    if (want_bound && !g_vm_step_bounded) {
        g_vm_step_unbounded_n++;
        /* 묶이지 않은 왕복은 «그 자체가 조사 대상» 이다 — 몇 번인지가 아니라
         * 무엇이었는지가 다음 갭 제거 작업의 입력이 된다.  처음 몇 개만 이름을
         * 부른다(핫패스가 아니고 부팅 전체에서 한 자릿수다). */
        static UINT32 named;
        if (named++ < 12)
            fprintf(stderr, "[leaf-unbounded] #%lu exit=%u dbg=%d other=%d rip=%llx\n",
                    (unsigned long)g_vm_step_unbounded_n, k->run->exit_reason,
                    dbg_exits, other_exits, (unsigned long long)vcpu_rip(v));
    }

    /* Deferred-ACK confirmation: once KVM has actually injected the queued IRQ
     * into the guest (interrupt.injected cleared), the ISR bit is genuine (the
     * guest CPU has taken the interrupt) — only THEN may the PIC be ACKed, or a
     * phantom ISR bit a guest non-specific EOI mis-clears permanently strands a
     * lower line (keyboard IRQ1 wedge).  The PIC ACK itself is guest-side: we
     * just record the confirmed vector; the run loop drains it via
     * irq_delivered_vector() and ACKs.  Until delivery the latch stays set; the
     * entry retry above keeps the PIC IRR bit pending so nothing is lost. */
    if (g_deliver_track_vec >= 0) {
        struct kvm_vcpu_events ev;
        memset(&ev, 0, sizeof ev);
        if (ioctl(k->vcpufd, KVM_GET_VCPU_EVENTS, &ev) != 0 || !ev.interrupt.injected) {
            g_delivered_vec = g_deliver_track_vec;   /* confirmed → run loop ACKs */
            lapic_irqlog('C', g_deliver_track_vec, (int)k->run->exit_reason);
            g_deliver_track_vec = -1;
        } else lapic_irqlog('c', g_deliver_track_vec, (int)k->run->exit_reason);
    }
    /* §stall-watch (LAPIC_STATS) — freeze the kernel trace (ftrace) and dump our ring the moment the impossible state shows */
    if (k->run->exit_reason == KVM_EXIT_HLT && k->run->if_flag) {
        static BOOLEAN fired;
        static int on = -1;
        int sv;
        if (on < 0) on = getenv("LAPIC_STATS") != NULL;
        if (on && !fired && (sv = lapic_stall_vec()) >= 0) {
            fired = TRUE;
            int fd = open("/sys/kernel/tracing/tracing_on", O_WRONLY);
            if (fd >= 0) { if (write(fd, "0", 1) != 1) {} close(fd); }
            serial_printf("[stall] ★vector %x in service and pending · guest HLT with IF=1 — trace frozen (fd %d)\n", (UINT64)sv, (INT64)fd);
            lapic_irqlog_dump();
        }
    }
    /* §split-irqchip §vapic — 커널 LAPIC 이 본 TPR 접근: 그 명령을 패치한다 (QEMU kvm 길: RIP 는 명령 «뒤»). */
    /* ★§vapic-event (12-26) — KVM 은 TPR 기록을 KVM_REQ_EVENT 가 걸린 진입에서만 쓰고 (sync_to_vapic) 나올 때는 늘 읽어 APIC TPR 을
     *   덮는다 (sync_from_vapic).  이 exit 뒤에 EVENT 없이 들어가면 방금의 TPR 쓰기가 옛 기록 값으로 되돌아간다 — XP 부팅 때 IRQL 이
     *   높은 채 굳어 블루스크린.  레지스터를 다시 실으면 (__set_regs) EVENT 가 걸린다: QEMU 는 이 exit 마다 늘 그렇게 한다. */
    if (g_split && k->run->exit_reason == KVM_EXIT_TPR_ACCESS) {
        vapic_tpr_access(k->run->tpr_access.is_write != 0);
        k->regs_dirty = TRUE;
    }
}

/* Hand the run loop the vector vmrun confirmed delivered (and clear it), or -1.
 * The run loop turns this into the PIC ACK (IRR→ISR) — see the deferred-ACK note
 * in kvm_vmrun.  Facility-side this is pure reporting; no PIC knowledge here. */
static int kvm_irq_delivered_vector(vcpu_t *v)
{
    (void)v;
    int vec = g_delivered_vec;
    g_delivered_vec = -1;
    return vec;
}

/* ================================================================== */
/* Exit info                                                           */
/* ================================================================== */

static vm_exit_t kvm_get_exit_reason(vcpu_t *v)
{
    struct kvm_run *r = KV(v)->run;
    switch (r->exit_reason) {
    case KVM_EXIT_HLT:              return VM_EXIT_HLT;
    case KVM_EXIT_IO:               return VM_EXIT_IOIO;
    case KVM_EXIT_MMIO:             return VM_EXIT_NPF;
    case KVM_EXIT_INTR:             return VM_EXIT_INTR;
    case KVM_EXIT_IRQ_WINDOW_OPEN:  return VM_EXIT_IRQ_WINDOW;
    case KVM_EXIT_TPR_ACCESS:       return VM_EXIT_INTR;      /* §split-irqchip — kvm_vmrun 끝에서 vapic 이 처리했다 */
    case KVM_EXIT_SHUTDOWN:         return VM_EXIT_SHUTDOWN;
#ifdef KVM_EXIT_X86_RDMSR
    case KVM_EXIT_X86_RDMSR:
    case KVM_EXIT_X86_WRMSR:        return VM_EXIT_MSR;
#endif
#ifdef KVM_EXIT_HYPERCALL
    case KVM_EXIT_HYPERCALL:        return VM_EXIT_VMMCALL;
#endif
    default:                        return VM_EXIT_UNKNOWN;
    }
}

static UINT8 kvm_get_exit_excp_vec(vcpu_t *v)
{
    /* Guest exceptions are normally delivered to the guest IDT in-kernel; an
     * exception only surfaces to userspace under guest_debug.  TODO: phase-4
     * exception-intercept story.  Best-effort read of the pending vector. */
    struct kvm_vcpu_events ev;
    if (ioctl(KV(v)->vcpufd, KVM_GET_VCPU_EVENTS, &ev) < 0) return 0;
    return ev.exception.nr;
}

static vm_io_info_t kvm_get_io_info(vcpu_t *v)
{
    struct kvm_run *r = KV(v)->run;
    vm_io_info_t io = {0};
    io.port     = r->io.port;
    io.is_in    = (r->io.direction == KVM_EXIT_IO_IN);
    io.size     = r->io.size;
    io.is_rep   = (r->io.count > 1);
    io.is_str   = FALSE;       /* KVM coalesces string I/O into count*size at
                                * io.data_offset and does the guest-memory
                                * access itself; the run loop transfers the
                                * batch via service_string_io (count>1) rather
                                * than reconstructing INS/OUTS — so is_str stays
                                * FALSE; the port side is replayed through the
                                * per-port single-access handlers. */
    io.count    = r->io.count ? r->io.count : 1;
    io.addr_size = 2;
    io.seg       = VM_SEG_DS;
    io.next_rip  = r->io.count ? KV(v)->regs.rip : KV(v)->regs.rip; /* KVM advances rip past the insn */
    return io;
}

static vm_npf_info_t kvm_get_npf_info(vcpu_t *v)
{
    struct kvm_run *r = KV(v)->run;
    vm_npf_info_t n = {0};
    n.gpa      = r->mmio.phys_addr;
    n.is_write = r->mmio.is_write;
    n.is_exec  = FALSE;
    n.next_rip = KV(v)->regs.rip;
    return n;
}

/* MMIO data channel.  On KVM the kernel decodes the faulting access and hands
 * us run->mmio = { phys_addr, data[8], len, is_write } — so unlike SVM/VMX we
 * never decode the instruction.  get_mmio_info exposes that decoded access;
 * complete_mmio_read writes the device's read result back into run->mmio.data
 * so the kernel completes the load when we re-enter KVM_RUN. */
static vm_mmio_info_t kvm_get_mmio_info(vcpu_t *v)
{
    struct kvm_run *r = KV(v)->run;
    vm_mmio_info_t m = {0};
    m.gpa      = r->mmio.phys_addr;
    m.is_write = r->mmio.is_write;
    m.size     = r->mmio.len;
    UINT32 n = r->mmio.len > 8 ? 8 : r->mmio.len;   /* pack <=8 bytes LE */
    for (UINT32 i = 0; i < n; i++)
        m.value |= (UINT64)r->mmio.data[i] << (i * 8);
    return m;
}

static void kvm_complete_mmio_read(vcpu_t *v, UINT64 value)
{
    struct kvm_run *r = KV(v)->run;
    UINT32 n = r->mmio.len > 8 ? 8 : r->mmio.len;
    for (UINT32 i = 0; i < n; i++)
        r->mmio.data[i] = (UINT8)(value >> (i * 8));
}

/* MSR data channel — see vm_msr_info_t.  KVM decoded the instruction for us, so
 * index/direction/value arrive ready; the run loop applies the model and calls
 * complete_msr with the outcome. */
static vm_msr_info_t kvm_get_msr_info(vcpu_t *v)
{
    struct kvm_run *r = KV(v)->run;
    vm_msr_info_t m = {0};
#ifdef KVM_EXIT_X86_RDMSR
    m.index    = r->msr.index;
    m.is_write = (r->exit_reason == KVM_EXIT_X86_WRMSR);
    m.value    = r->msr.data;
#else
    (void)r;
#endif
    return m;
}

/* error != 0 makes KVM inject #GP(0) on re-entry — the correct answer for an
 * index nobody models, and the same thing the guest saw before this channel
 * existed (KVM refused it in-kernel).  For a serviced RDMSR the value goes back
 * through run->msr.data. */
static void kvm_complete_msr(vcpu_t *v, BOOLEAN ok, UINT64 value)
{
    struct kvm_run *r = KV(v)->run;
#ifdef KVM_EXIT_X86_RDMSR
    r->msr.error = ok ? 0 : 1;
    if (ok && r->exit_reason == KVM_EXIT_X86_RDMSR)
        r->msr.data = value;
    /* A2 — a guest WRMSR 1Bh went to our local APIC (msr_emu); KVM's copy (and so its CPUID.APIC) follows on
     * the next push.  The cached sregs are this exit's, so dirtying them pushes nothing stale. */
    if (ok && r->exit_reason == KVM_EXIT_X86_WRMSR && r->msr.index == 0x1B && lapic_present()) {
        SR(KV(v)).apic_base = kvm_model_apic_base(SR(KV(v)).apic_base);
        KV(v)->sregs_dirty = TRUE;
    }
#else
    (void)r; (void)ok; (void)value;
#endif
}

/* PIO IN data channel.  ioport_dispatch put the read result in RAX (set_rax);
 * KVM, however, loads the IN destination register from run->io.data_offset on
 * re-entry — NOT from a userspace KVM_SET_REGS — so the result must be copied
 * there or the guest reads stale data (0).  Single-access only (count==1); the
 * string/rep INS path is a later increment (get_io_info forces is_str=FALSE). */
static void kvm_complete_io_read(vcpu_t *v, UINT8 size)
{
    struct kvm_run *r = KV(v)->run;
    UINT64 rax = KV(v)->regs.rax;
    UINT8 *data = (UINT8 *)r + r->io.data_offset;
    UINT32 n = size > 8 ? 8 : size;
    for (UINT32 i = 0; i < n; i++)
        data[i] = (UINT8)(rax >> (i * 8));
}

/* ★§pit-fuse (12-11 사용자 «정품 커널 메모장 30 %») — Win98 VMM 의 카운터 0 읽기 (c0053bb1 · 메모장 창 열기 PIT exit 의 사실상 전부):
 *     out 43h,al ; jmp $+2 ; jmp $+2 ; in al,40h ; jmp $+2 ; jmp $+2 ; mov ah,al ; in al,40h ; xchg ah,al ; ret
 *   = 사용자 공간 exit 3 번 (exit 마다 VMSCAPE IBPB).  정품 커널에선 8254 를 커널에 못 둔다 (카운터 2 GATE · §kirq-pit) — 대신 첫 exit 에서
 *   뒤따르는 단순한 명령을 여기서 이어 실행한다: jmp $+2 · nop · PIT 포트 (40–43) 의 `in al,ib` / `out ib,al` · mov ah,al · xchg ah,al.
 *   모르는 명령에서 멈춘다 · 최대 12 개.  첫 명령의 효과 (AL · RIP) 도 여기서 — RIP 가 바뀌면 KVM 은 미뤄 둔 완료를 버린다
 *   (complete_fast_pio_in/out 의 linear rip 검사).  조건: 링 0 (보호 모드) 또는 실 모드 · V86 아님 · TF 꺼짐 · 게스트 디버그 꺼짐 ·
 *   long mode 아님.  명령 사이에 들어올 인터럽트는 몇 명령 늦는다 (ns 단위).  ★게스트의 하드웨어 실행 중단점 (DR7) 은 보지 않는다.
 *   `HV_PIT_FUSE=0` = 끔. */
static int g_pit_fuse = -1;
static UINT64 g_pit_fuse_n, g_pit_fuse_exits;
static BOOLEAN kvm_fuse_fetch(vcpu_t *v, kvm_vcpu_t *k, UINT64 rip, UINT8 *b, int n)
{
    for (int i = 0; i < n; i++) {
        UINT64 ip = rip + (UINT64)i;
        if (!SR(k).cs.db) { if (ip > 0xFFFF) return FALSE; }
        UINT32 lin = (UINT32)(SR(k).cs.base + ip), phys;
        if (SR(k).cr0 & (1ull << 31)) { if (!guest_lin_to_phys(v, lin, &phys)) return FALSE; }
        else phys = lin;
        b[i] = mem_read8(phys);
    }
    return TRUE;
}
static int kvm_io_fuse(vcpu_t *v, UINT16 port, BOOLEAN is_in)
{
    if (port < 0x40 || port > 0x43) return 0;
    if (g_pit_fuse < 0) { const char *e = getenv("HV_PIT_FUSE"); g_pit_fuse = !(e && e[0] == '0'); }
    if (!g_pit_fuse) return 0;
    kvm_vcpu_t *k = KV(v);
    if (!kvm_gdbg_off() || (k->regs.rflags & ((1ull << 8) | (1ull << 17))) || (SR(k).efer & (1ull << 10))) return 0;
    if ((SR(k).cr0 & 1) && (SR(k).cs.selector & 3)) return 0;
    UINT64 rip0 = k->regs.rip, rax0 = k->regs.rax, rip = rip0, rax = rax0;
    UINT8 b[2];
    /* 첫 명령 = 이 exit 의 것인가 (포트 · 방향) — 아니면 손대지 않는다 */
    if (!kvm_fuse_fetch(v, k, rip, b, 2)) return 0;
    if (b[0] == (is_in ? 0xE4 : 0xE6) && b[1] == port) rip += 2;
    else if (b[0] == (is_in ? 0xEC : 0xEE) && (UINT16)k->regs.rdx == port) rip += 1;
    else return 0;
    int n = 0, nio = 0;
    for (int i = 0; i < 12; i++) {
        if (!kvm_fuse_fetch(v, k, rip, b, 2)) break;
        if (b[0] == 0xEB && b[1] == 0x00) rip += 2;                                   /* jmp $+2 */
        else if (b[0] == 0x90) rip += 1;                                              /* nop */
        else if (b[0] == 0x8A && b[1] == 0xE0) { rax = (rax & ~0xFF00ull) | ((rax & 0xFF) << 8); rip += 2; }          /* mov ah,al */
        else if (b[0] == 0x86 && (b[1] == 0xE0 || b[1] == 0xC4)) {                                                  /* xchg ah,al */
            rax = (rax & ~0xFFFFull) | ((rax & 0xFF) << 8) | ((rax >> 8) & 0xFF); rip += 2; }
        else if ((b[0] == 0xE4 || b[0] == 0xE6) && b[1] >= 0x40 && b[1] <= 0x43) {                                 /* in al,ib · out ib,al */
            ioport_io_t io = { .port = b[1], .is_in = (b[0] == 0xE4), .size = 1 };
            k->regs.rax = rax;
            ioport_dispatch(&io);                    /* IN: 캐시된 RAX 의 AL 에 결과 · OUT: AL 을 읽는다 */
            rax = k->regs.rax; rip += 2; nio++;
        } else break;
        n++;
    }
    if (!nio) { k->regs.rip = rip0; k->regs.rax = rax0; return 0; }   /* 이어 실행할 IO 가 없었다 — 예전 길 (KVM 의 완료) */
    k->regs.rip = rip; k->regs.rax = rax; k->regs_dirty = TRUE;
    g_pit_fuse_n += (UINT64)nio; g_pit_fuse_exits++;
    if ((g_pit_fuse_exits & (g_pit_fuse_exits - 1)) == 0 && g_pit_fuse_exits >= 1024)
        engine_log("[kvm] §pit-fuse: exit %u 번에 IN/OUT %u 개를 이어 실행 (exit 아낌)\n", g_pit_fuse_exits, g_pit_fuse_n);
    return n + 1;
}

/* Symmetric to complete_io_read for the OUT direction — see vm.h.  Loads the
 * captured OUT value from run->io.data_offset into the cached RAX so the write
 * handler's GET_RAX is correct even for a per-word OUTS (whose operand is in
 * guest memory, not AX).  Cache-only; the guest register is left untouched. */
static void kvm_prime_io_write(vcpu_t *v, UINT8 size)
{
    struct kvm_run *r = KV(v)->run;
    UINT8 *data = (UINT8 *)r + r->io.data_offset;
    UINT8  n    = size > 8 ? 8 : size;
    UINT64 mask = (n >= 8) ? ~0ULL : ((1ULL << (n * 8)) - 1);
    UINT64 val  = 0;
    for (UINT8 i = 0; i < n; i++)
        val |= (UINT64)data[i] << (i * 8);
    KV(v)->regs.rax = (KV(v)->regs.rax & ~mask) | (val & mask);
}

/* Complete + clear KVM's deferred PIO completion WITHOUT entering the guest.  KVM
 * leaves rip AT the I/O insn on KVM_EXIT_IO and runs the completion (the rip
 * advance) at the NEXT KVM_RUN.  A run-loop path that breaks out with that
 * completion still pending — the markverify replay stopping at its END-marker OUT
 * — would otherwise have the next KVM_RUN run it against a fresh KVM_SET_REGS
 * baseline, advancing THAT rip past the old insn's length (the +2 IP-shift the
 * sweep hit).  run->immediate_exit runs the pending completion (advancing rip past
 * THIS OUT) at the top of KVM_RUN, then returns before guest entry.  See vm.h. */
static void kvm_flush_pending_io(vcpu_t *v)
{
    kvm_vcpu_t *k = KV(v);
    kvm_push_regs(k);                    /* rip AT the OUT (+ any dirty regs) -> kernel */
    k->sync_ok = FALSE;                  /* §sync-regs — 이 KVM_RUN 뒤로는 ioctl 로 읽는다 */
    k->run->immediate_exit = 1;
    if (ioctl(k->vcpufd, KVM_RUN, 0) < 0 && errno != EINTR) perror("KVM_RUN(flush)");
    if (g_dirty_log) g_dl_ran = TRUE;   /* §dl-stage */
    if (g_cm_ring) kvm_coalesced_drain(v);   /* §hv-coalesce */
    k->run->immediate_exit = 0;
    k->run->exit_reason = KVM_EXIT_INTR; /* benign — must not be re-dispatched */
    kvm_pull_regs(k);                    /* rip now past the OUT; completion cleared */
}

/* §leaf-complete (vm.h) — 밀린 완료를 돌리고 «새 exit 가 났나» 를 돌려준다.  rc<0/EINTR
 * = immediate_exit 에 닿았다 = 완료가 exit 없이 끝났다.  rc==0 = 완료 도중 새 exit
 * (rep 의 다음 MMIO/IO 반복) — run 페이지에 그 exit 가 실려 있으니 호출자가 서비스한다.
 * 다른 exit(INTERNAL_ERROR 등)는 끝난 것으로 본다 — 게스트에 진입하지 않았으니
 * 완료 자체는 소비됐다. */
static BOOLEAN kvm_run_pending_completion(vcpu_t *v)
{
    kvm_vcpu_t *k = KV(v);
    if (g_kvm_dead) return FALSE;
    kvm_push_regs(k);
    k->sync_ok = FALSE;                  /* §sync-regs */
    k->run->immediate_exit = 1;
    int rc = ioctl(k->vcpufd, KVM_RUN, 0);
    if (g_dirty_log) g_dl_ran = TRUE;   /* §dl-stage */
    int e  = errno;
    if (g_cm_ring) kvm_coalesced_drain(v);   /* §hv-coalesce — 완료가 REP 의 다음 반복을 커널 안에서 돌렸을 수 있다 */
    k->run->immediate_exit = 0;
    BOOLEAN more = FALSE;
    if (rc < 0) {
        if (e != EINTR) perror("KVM_RUN(complete)");
        k->run->exit_reason = KVM_EXIT_INTR; /* benign — must not be re-dispatched */
    } else {
        more = (k->run->exit_reason == KVM_EXIT_IO || k->run->exit_reason == KVM_EXIT_MMIO);
        if (!more) k->run->exit_reason = KVM_EXIT_INTR;
    }
    kvm_pull_regs(k);
    return more;
}

/* String/REP PIO data channel.  For INS/OUTS the kernel batched `count` items
 * into run->io.data_offset (and already did the ES:DI / DS:SI guest-memory
 * access — including DF direction and the address increment).  Expose that raw
 * buffer; the run loop walks it and dispatches each item to the guest device
 * (the device dispatch is its job, not this facility's — see vcpu.c's
 * service_string_io).  Only the backend knows where the kernel put the batch. */
static UINT8 *kvm_io_str_buf(vcpu_t *v)
{
    struct kvm_run *r = KV(v)->run;
    return (UINT8 *)r + r->io.data_offset;
}

/* ★INS/OUTS 판별 — KVM_EXIT_IO 는 rip 을 그 명령에 둔 채 나온다.  CS.base+rip 의 바이트를
 * (페이징이면 KVM_TRANSLATE 로) 읽어 접두사를 건너뛰고 6C~6F 인가를 본다.  못 읽으면 FALSE
 * (옛 동작 = IN/OUT 으로 취급).  vm.h `io_is_string` 참조. */
static BOOLEAN kvm_io_is_string(vcpu_t *v)
{
    kvm_vcpu_t *k = KV(v);
    UINT64 lin = SR(k).cs.base + k->regs.rip;
    UINT8 b[16];                 /* b[0] = rip-1 (뒤를 본다) · b[1..15] = rip.. */
    UINT32 i;
    /* §iostr-walk (2026-12-02) — 한 번에 여러 원소를 실어 온 exit (count > 1) 는 문자열 명령뿐이다 (IN/OUT 은 늘 1). */
    if (k->run->io.count > 1) return TRUE;
    if ((SR(k).cr0 & (1ull << 31)) && g_iostr_walk && !(SR(k).efer & (1ull << 10))) {
        /* §iostr-walk — 페이지 표를 우리가 게스트 RAM 에서 걷는다 (guest_lin_to_phys · 2 단계 · PSE · PAE — KVM_TRANSLATE 와 같은
         *   걷기를 ioctl 없이 · exit 당 ≈1.3 µs).  long mode (EFER.LMA) 는 그 걷기 밖이라 아래 KVM_TRANSLATE 길.  `HV_IOSTR_WALK=0` = 예전 길. */
        for (i = 0; i < 16; ) {
            UINT32 a = (UINT32)(lin - 1 + i), p;
            UINT32 chunk = KVM_PAGE_SIZE - (a & (KVM_PAGE_SIZE - 1));
            if (chunk > 16 - i) chunk = 16 - i;
            if (guest_lin_to_phys(v, a, &p)) for (UINT32 j = 0; j < chunk; j++) b[i + j] = mem_read8(p + j);
            else memset(&b[i], 0x90, chunk);
            i += chunk;
        }
    } else if ((SR(k).cr0 & (1ull << 31)) && g_iostr_page) {
        /* §iostr-page — 바이트마다 KVM_TRANSLATE (16 번 · IO exit 당 ≈6 µs) 대신 페이지마다 한 번.  못 읽는 페이지의 바이트는
         *   예전처럼 0x90.  `HV_IOSTR_PAGE=0` 이면 예전 길. */
        for (i = 0; i < 16; ) {
            UINT64 a = lin - 1 + i;
            UINT32 chunk = (UINT32)(KVM_PAGE_SIZE - (a & (KVM_PAGE_SIZE - 1)));
            if (chunk > 16 - i) chunk = 16 - i;
            if (!kvm_watch_read_lin(k, a, &b[i], (int)chunk)) memset(&b[i], 0x90, chunk);
            i += chunk;
        }
    } else if (SR(k).cr0 & (1ull << 31)) {
        for (i = 0; i < 16; i++)
            if (!kvm_watch_read_lin(k, lin - 1 + i, &b[i], 1)) b[i] = 0x90;
    } else {
        for (i = 0; i < 16; i++) b[i] = mem_read8((UINT32)(lin - 1 + i));
    }
    /* ★KVM 의 rip 규약이 폼마다 다르다 (striosem 실측): REP 문자열은 rip 이 그 명령에 남고(반복이
     *   남았을 수 있다), **REP 없는 INS/OUTS 는 emulator 가 되쓰기를 마쳐 rip 이 다음 명령**이다.
     *   IN/OUT 은 rip 이 그 명령이다.  ∴ 앞을 먼저 본다 — IN/OUT 이면 아니고, 6C~6F 면 맞고 —
     *   그 밖이면 «직전 바이트» 가 6C~6F 인가로 (REP 없는 문자열 op 는 마지막 바이트가 opcode). */
    /* ★★rip «에 있는» 명령이 IN/OUT 이라도 그것이 «이 exit» 인지는 exit 의 사실(포트·방향·폭)로
     *   대조한다.  실측(R3 ⓚ, tcpustr SWEEP): 폼 `outsb` 바로 뒤에 END 마커 `out 0xE9, al` 이 와서
     *   「rip 에 OUT 이 있다」만으로 IN/OUT 으로 읽었고, OUTS 의 메모리 바이트가 AL 에 실리고
     *   마커 OUT 까지 rip 이 건너뛰었다.  포트가 다르면(E9 ≠ 80) 그 OUT 은 이 exit 가 아니다.
     *   ★남는 모호함: 문자열 op 뒤에 «같은 DX·방향·폭» 의 IN/OUT 이 붙는 꼴 — 그때는 IN/OUT 으로
     *     읽는다 (이론상의 꼴; 두 exit 의 rip 이 같아 바이트로는 가를 수 없다). */
    {   struct kvm_run *r = k->run;
        UINT8  xdir  = r->io.direction;                 /* KVM_EXIT_IO_IN=0 / OUT=1 */
        UINT8  xsize = r->io.size;
        UINT16 xport = r->io.port;
        BOOLEAN osz = FALSE;
        for (i = 1; i < 15; i++) {
            UINT8 p = b[i];
            if (p == 0x66) { osz = TRUE; continue; }
            if (p == 0x67 || p == 0xF2 || p == 0xF3 || p == 0xF0 ||
                p == 0x26 || p == 0x2E || p == 0x36 || p == 0x3E || p == 0x64 || p == 0x65) continue;
            if (p >= 0x6C && p <= 0x6F) return TRUE;
            if (p == 0xE4 || p == 0xE5 || p == 0xE6 || p == 0xE7 ||
                p == 0xEC || p == 0xED || p == 0xEE || p == 0xEF) {
                BOOLEAN dir_out = (p == 0xE6 || p == 0xE7 || p == 0xEE || p == 0xEF);
                BOOLEAN wide    = (p & 1u) != 0u;
                BOOLEAN db      = SR(k).cs.db != 0;
                UINT8   size    = wide ? ((osz != db) ? 4u : 2u) : 1u;   /* 66 은 CS.D 의 기본을 뒤집는다 */
                if ((dir_out ? 1u : 0u) != xdir || size != xsize) return TRUE;
                if (p <= 0xE7) return (UINT16)b[i + 1] != xport;   /* imm8 포트 */
                return (UINT16)(k->regs.rdx & 0xFFFFu) != xport;   /* DX 포트 */
            }
            break;
        }
    }
    return (b[0] >= 0x6C && b[0] <= 0x6F);
}

static UINT64 kvm_get_raw_exit(vcpu_t *v) { return KV(v)->run->exit_reason; }

static UINT8 kvm_get_intr_vector(vcpu_t *v)
{
    /* The host-INTR vector that caused a KVM_EXIT_INTR is not exposed to
     * userspace (the host kernel already took it).  Our run loop only needs to
     * know that a host interrupt occurred so it can re-poll; return 0. */
    (void)v; return 0;
}

/* Host interrupt handling: in a Linux process the host kernel owns host IRQs;
 * there is nothing to manually unmask/mask around a device handler the way
 * svm/vmx do (GIF/IF).  No-ops. */
static void kvm_enable_host_intr(vcpu_t *v)  { (void)v; }
static void kvm_disable_host_intr(vcpu_t *v) { (void)v; }

/* ================================================================== */
/* Second-level address translation = KVM memory slots                 */
/* ================================================================== */

/* Change one guest page's R/W/X without moving its host backing. */
static void hvt_page(UINT64 page);            /* §hyb-hvt — 아래 */
static void hvt_range(UINT64 gpa, UINT64 size);
static void kvm_set_page_perm_impl(vcpu_t *v, UINT64 gpa, BOOLEAN rd, BOOLEAN wr, BOOLEAN ex);
static void kvm_set_page_perm(vcpu_t *v, UINT64 gpa, BOOLEAN rd, BOOLEAN wr, BOOLEAN ex)
{
    kvm_set_page_perm_impl(v, gpa, rd, wr, ex);
    hvt_page(gpa & ~(UINT64)(KVM_PAGE_SIZE - 1));   /* §hyb-hvt */
}
static void kvm_set_page_perm_impl(vcpu_t *v, UINT64 gpa, BOOLEAN rd, BOOLEAN wr, BOOLEAN ex)
{
    (void)v;
    UINT8 kind = kvm_perm_kind(rd, wr);
    UINT64 pn = gpa / KVM_PAGE_SIZE;
    /* Keep the host_kvm_mem perm shadow (guest_pages_perm) in lockstep with the
     * KVM slot map for in-window pages.  mmio.c's region_for() reads
     * guest_pages_perm to decide trap-vs-RAM (a W page = direct RAM, not MMIO);
     * without this a device's read-only flip (e.g. the VGA planar trap) traps
     * the KVM slot while region_for still sees stale W and routes the trapping
     * write to plain RAM → the NPF goes unhandled and the guest faults.  The
     * bare-metal backend keeps this shadow too.  (High pages are owned by
     * g_himap below; the dev-box never reads the high window via our emulation.) */
    if (pn < g_guest_num_pages && guest_pages_perm)
        guest_pages_perm[pn] = (UINT8)((rd ? GUEST_PERM_R : 0) |
                                       (wr ? GUEST_PERM_W : 0) |
                                       (ex ? GUEST_PERM_X : 0));
    if (pn >= g_managed_pages) {
        /* A page carved out of the relocatable region slot (the LFB) — §region-hole. */
        kvm_region_hole_note(gpa & ~(UINT64)(KVM_PAGE_SIZE - 1), rd || wr);
        /* Above-window: only meaningful if the page already has a backing
         * (set via remap_page); perm-only changes on an unmapped high page
         * have nothing to apply. */
        kvm_hipage_t *e = kvm_himap_entry(gpa & ~(UINT64)(KVM_PAGE_SIZE - 1));
        if (e && e->hva && e->kind != kind) { e->kind = kind; g_slots_dirty = TRUE; }
        /* Keep the JIT's above-RAM mirror (guest_himap) in lockstep so
         * its mem_read/mem_write resolve the high alias with the right perms. */
        guest_himap_note_perm(gpa, rd, wr, ex);
        return;
    }
    if (g_pagemap[pn].kind != kind) { g_pagemap[pn].kind = kind; g_slots_dirty = TRUE; }
}

/* Change one guest page's host backing AND perms (SMRAM overlay, ROM shadow).
 * hpa is a host-virtual address in our model (the abstraction calls it hpa, but
 * KVM slots take a userspace_addr — our backends pass host pointers). */
static void kvm_remap_page_impl(vcpu_t *v, UINT64 gpa, UINT64 hpa, BOOLEAN rd, BOOLEAN wr, BOOLEAN ex);
static void kvm_remap_page(vcpu_t *v, UINT64 gpa, UINT64 hpa, BOOLEAN rd, BOOLEAN wr, BOOLEAN ex)
{
    kvm_remap_page_impl(v, gpa, hpa, rd, wr, ex);
    hvt_page(gpa & ~(UINT64)(KVM_PAGE_SIZE - 1));   /* §hyb-hvt */
}
static void kvm_remap_page_impl(vcpu_t *v, UINT64 gpa, UINT64 hpa, BOOLEAN rd, BOOLEAN wr, BOOLEAN ex)
{
    (void)v;
    UINT8 kind = kvm_perm_kind(rd, wr);
    void *hva = (void *)(uintptr_t)hpa;
    UINT64 pn = gpa / KVM_PAGE_SIZE;
    /* Mirror the new backing + perms into the host_kvm_mem shadow (guest_pages /
     * guest_pages_perm) for in-window pages, which our emulation (mmio
     * region_for, mem_read/write) consults — see kvm_set_page_perm. */
    if (pn < g_guest_num_pages) {
        if (guest_pages)      guest_pages[pn] = (UINT8 *)(hpa & ~0xFFFULL);
        if (guest_pages_perm) guest_pages_perm[pn] = (UINT8)((rd ? GUEST_PERM_R : 0) |
                                                             (wr ? GUEST_PERM_W : 0) |
                                                             (ex ? GUEST_PERM_X : 0));
    }
    if (pn >= g_managed_pages) {
        /* Above the RAM window (e.g. SeaBIOS high alias 0xFFFC0000+) — track in
         * the sparse high map; rebuild emits coalesced slots for it. */
        kvm_hipage_t *e = kvm_himap_entry(gpa & ~(UINT64)(KVM_PAGE_SIZE - 1));
        if (e && (e->kind != kind || e->hva != hva)) {
            e->kind = kind; e->hva = hva; g_slots_dirty = TRUE;
        }
        /* Mirror the backing + perms into the JIT's above-RAM table
         * (guest_himap) so its mem_read fetches the REAL ROM bytes at the high
         * alias instead of zeros — the JIT high-alias boot divergence. */
        guest_himap_note(gpa, hpa,
                         (UINT8)((rd ? GUEST_PERM_R : 0) |
                                 (wr ? GUEST_PERM_W : 0) |
                                 (ex ? GUEST_PERM_X : 0)));
        guest_himap_note_perm(gpa, rd, wr, ex);
        return;
    }
    if (g_pagemap[pn].kind != kind || g_pagemap[pn].hva != hva) {
        g_pagemap[pn].kind = kind;
        g_pagemap[pn].hva  = hva;
        g_slots_dirty = TRUE;
    }
}

/* Dedicated relocatable region slot (VBE LFB 8MB, DESIGN-VBE-LFB.md D1).
 * A single KVM memslot at a high fixed slot number (KVM_REGION_SLOT), above every
 * number the rebuild hands out, so kvm_rebuild_slots never deletes or re-emits
 * it — it survives every RAM-map rebuild.
 * RWX/EPT-direct, no dirty-log: the renderer scans the host backing (vs.memory)
 * directly (D3), so no per-write trap and no KVM_GET_DIRTY_LOG.
 *
 * §region-lazy — 장치는 «원하는 상태» 만 적고, KVM 슬롯은 이 VM 이 실제로 들어가기 직전
 * (kvm_vmrun · kvm_backend_flush_slots)에 맞춘다.  KVM 슬롯은 HV 엔진이 게스트를 돌릴 때만
 * 쓰인다 — JIT 이 도는 동안 고칠 이유가 없고, 고치면 비싸다(슬롯 하나 지웠다 걸기가 0.5 ms,
 * 중첩 KVM 에선 수 ms).  Cirrus 의 시스템→화면 BitBLT 는 BLT 마다 LFB 를 내렸다 다시 올린다
 * (vbe.c cl_memsys_arm · cl_blt_status_clear) — 메뉴 하나가 수십 번이다.  진입 사이에 내렸다
 * 올린 짝은 아무 일도 안 한다.  HV 축에서도 장치 코드는 KVM_RUN 밖에서 돌므로 «다음 진입
 * 직전» 이 곧 «즉시» 다. */
/* §region-hole — a device carves single pages out of the region with
 * vm_set_page_perm(page, no access) so they fault to its MMIO handler: the Cirrus
 * BitBLT register window in the LFB's last page (vbe.c §clmmio-pciaddr, SR17 b6 —
 * the Win9x Cirrus driver's placement).  The JIT honours that through its own perm
 * mirror; a KVM slot has no per-page perm, so until 2026-10-30 the carve was
 * dropped on this axis and the driver's BLT register writes landed in VRAM — every
 * blit silently skipped (Win98 boxes without text or contents under CPU=HV_ONLY).
 * The slot is now emitted as the pieces between the holes (KVM_REGION_SLOT + i). */
/* ★Holes are page RANGES (since 2026-11-28 · Voodoo3 V3): the Voodoo3 driver puts its
 * CMDFIFO — tens of pages — inside the linear window, and stores there must reach the
 * engine.  A page carved next to an existing hole extends it, so a device carving a run
 * page by page takes one entry; giving back a middle page splits it (needs a free entry). */
#define KVM_REGION_HOLES 2u
/* §dual-head — one region per video card (DESIGN-DUAL-HEAD §5): card n's pieces
 * take slots KVM_REGION_SLOT + n*(KVM_REGION_HOLES+1) + i.  Until 2026-11-21 there
 * was one region, so under CPU=HV_ONLY the second card's LFB evicted the first's. */
#define KVM_REGIONS      VM_MAP_REGIONS
#define KVM_REGION_PIECES (KVM_REGION_HOLES + 1u)
typedef struct { UINT64 lo, hi; } kvm_hole_t;      /* [lo, hi) pages · lo == hi = free entry */
typedef struct { BOOLEAN on; UINT64 gpa; UINT64 size; void *hva; kvm_hole_t hole[KVM_REGION_HOLES]; } kvm_region_t;
static kvm_region_t g_region[KVM_REGIONS];        /* KVM 에 걸려 있는 것 */
static kvm_region_t g_region_want[KVM_REGIONS];   /* 장치가 원하는 것 */

static void kvm_map_region(vcpu_t *v, UINT32 idx, UINT64 gpa, UINT64 hva, UINT64 size, BOOLEAN enable)
{
    (void)v;
    if (idx >= KVM_REGIONS) return;
    kvm_region_t *w = &g_region_want[idx];
    UINT64 og = w->gpa, os_ = w->on ? w->size : 0;
    if (enable) {
        w->on = TRUE; w->gpa = gpa; w->size = size;
        w->hva = (void *)(uintptr_t)hva;
    } else w->on = FALSE;
    g_region_dirty = TRUE;
    hvt_range(og, os_);                              /* §hyb-hvt — 옛 자리와 새 자리 */
    if (enable) hvt_range(gpa, size);
}

/* A hole is taken only inside a region as it stands, then kept by gpa until the
 * device gives the page back (perm RWX) when it lets the window go. */
static void kvm_region_hole_note_impl(UINT64 page, BOOLEAN present);
static void kvm_region_hole_note(UINT64 page, BOOLEAN present)
{
    kvm_region_hole_note_impl(page, present);
    hvt_page(page);                                  /* §hyb-hvt */
}
static void kvm_region_hole_note_impl(UINT64 page, BOOLEAN present)
{
    const UINT64 P = KVM_PAGE_SIZE;
    for (UINT32 r = 0; r < KVM_REGIONS; r++) {
        kvm_hole_t *h = g_region_want[r].hole;
        for (UINT32 i = 0; i < KVM_REGION_HOLES; i++) {
            if (h[i].lo == h[i].hi || page < h[i].lo || page >= h[i].hi) continue;
            if (!present) return;                              /* already a hole */
            g_region_dirty = TRUE;
            if (page == h[i].lo) h[i].lo += P;
            else if (page + P == h[i].hi) h[i].hi -= P;
            else {                                             /* a middle page: split */
                for (UINT32 j = 0; j < KVM_REGION_HOLES; j++)
                    if (h[j].lo == h[j].hi) { h[j].lo = page + P; h[j].hi = h[i].hi; h[i].hi = page; return; }
                fprintf(stderr, "[KVM] ★region hole table full — page %llx stays a hole\n",
                        (unsigned long long)page);
                return;
            }
            if (h[i].lo == h[i].hi) h[i].lo = h[i].hi = 0;
            return;
        }
    }
    if (present) return;
    /* Only pages of a region itself — option-ROM unmaps clear high pages too. */
    for (UINT32 r = 0; r < KVM_REGIONS; r++) {
        kvm_region_t *w = &g_region_want[r];
        if (page < w->gpa || page >= w->gpa + w->size) continue;
        for (UINT32 i = 0; i < KVM_REGION_HOLES; i++)               /* next to a hole: grow it */
            if (w->hole[i].lo != w->hole[i].hi && (page == w->hole[i].hi || page + P == w->hole[i].lo)) {
                if (page == w->hole[i].hi) w->hole[i].hi += P; else w->hole[i].lo = page;
                g_region_dirty = TRUE;
                return;
            }
        for (UINT32 i = 0; i < KVM_REGION_HOLES; i++)
            if (w->hole[i].lo == w->hole[i].hi) { w->hole[i].lo = page; w->hole[i].hi = page + P; g_region_dirty = TRUE; return; }
        fprintf(stderr, "[KVM] ★region hole table full — page %llx stays mapped\n",
                (unsigned long long)page);
        return;
    }
}

/* ★§vbe-dirty (12-10 · 대조 벤치 H1) — LFB 슬롯에 KVM 더티 로그를 켜 렌더러가 «HV 가 쓴 VRAM 페이지» 만 다시 그리게 한다.
 *   렌더는 장치 워커 스레드에서 돈다 — 슬롯을 바꾸는 이 vCPU 쪽과 g_region_mx (잎 잠금 · 안에서 다른 잠금을 안 잡는다) 로 묶는다.
 *   g_vram_live = 지금 슬롯에 로그가 켜졌나 — 렌더러가 화면 대부분이 매 프레임 바뀌는 것을 보면 끈다 (폴트 비용 · vbe_render.c).
 *   VBE_DIRTY=0 = 예전 (로그 없음 · 늘 통째). */
static int g_vram_dl = -1;
static BOOLEAN g_vram_live = TRUE;
static pthread_mutex_t g_region_mx = PTHREAD_MUTEX_INITIALIZER;
static struct kvm_userspace_memory_region g_piece[KVM_REGIONS][KVM_REGION_PIECES];   /* 지금 놓인 조각 (memory_size 0 = 없음) */
static BOOLEAN vram_dl_on(void) { if (g_vram_dl < 0) { const char *e = getenv("VBE_DIRTY"); g_vram_dl = (e && *e == '0') ? 0 : 1; } return g_vram_dl == 1; }
static void kvm_apply_region_one(UINT32 r)
{
    const kvm_region_t w = g_region_want[r];
    kvm_region_t *cur = &g_region[r];
    const UINT32 slot0 = KVM_REGION_SLOT + r * KVM_REGION_PIECES;

    /* Identical target already mapped (or both off) -> nothing to do. */
    if (w.on == cur->on && (!w.on || (cur->gpa == w.gpa && cur->size == w.size &&
                                      cur->hva == w.hva &&
                                      !memcmp(cur->hole, w.hole, sizeof w.hole))))
        return;

    pthread_mutex_lock(&g_region_mx);                           /* §vbe-dirty */
    g_vram_ugen++;
    /* Tear the current pieces down (relocation, disable or a hole change).  Delete
     * by slot number (size 0), independent of the old gpa. */
    if (cur->on) {
        for (UINT32 i = 0; i < KVM_REGION_PIECES; i++) {
            struct kvm_userspace_memory_region del = { .slot = slot0 + i };
            ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, &del);
            g_piece[r][i].memory_size = 0;
        }
        cur->on = FALSE;
    }
    if (!w.on) { pthread_mutex_unlock(&g_region_mx); return; }

    /* The holes inside [gpa, gpa+size), ascending, clipped to it. */
    kvm_hole_t in[KVM_REGION_HOLES]; UINT32 n = 0;
    for (UINT32 i = 0; i < KVM_REGION_HOLES; i++) {
        kvm_hole_t h = w.hole[i];
        if (h.lo == h.hi || h.hi <= w.gpa || h.lo >= w.gpa + w.size) continue;
        if (h.lo < w.gpa) h.lo = w.gpa;
        if (h.hi > w.gpa + w.size) h.hi = w.gpa + w.size;
        in[n++] = h;
    }
    if (n == 2 && in[0].lo > in[1].lo) { kvm_hole_t x = in[0]; in[0] = in[1]; in[1] = x; }

    UINT64 at = w.gpa;
    for (UINT32 i = 0; i <= n; i++) {
        UINT64 end = (i < n) ? in[i].lo : w.gpa + w.size;
        if (end > at) {
            struct kvm_userspace_memory_region region = {
                .slot = slot0 + i, .flags = vram_dl_on() && g_vram_live ? KVM_MEM_LOG_DIRTY_PAGES : 0u,   /* §vbe-dirty */
                .guest_phys_addr = at, .memory_size = end - at,
                .userspace_addr = (UINT64)(uintptr_t)w.hva + (at - w.gpa),
            };
            if (ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0)
                perror("KVM_SET_USER_MEMORY_REGION(region)");
            else g_piece[r][i] = region;
        }
        at = (i < n) ? in[i].hi : end;
    }
    *cur = w;
    pthread_mutex_unlock(&g_region_mx);
}
/* §vbe-dirty — [base, base+len) 호스트 VRAM 중 지난번 이 함수 뒤로 HV 가 쓴 페이지를 bits (페이지 = (hva − base) / 4 KB) 에 OR.
 *   FALSE = 모른다 (로그 꺼짐 · 이 VRAM 의 조각이 없음 · ioctl 실패) — 부르는 쪽이 통째로 그린다.  렌더 스레드에서 부른다. */
BOOLEAN kvm_backend_vram_dirty(const UINT8 *base, UINT64 len, UINT8 *bits)
{
    if (!vram_dl_on() || g_vm_fd < 0) return FALSE;
    static UINT64 bm[(64u << 20) / 4096u / 64u];                   /* 조각 하나 64 MB 까지 */
    BOOLEAN any = FALSE, ok = TRUE;
    pthread_mutex_lock(&g_region_mx);
    if (!g_vram_live) ok = FALSE;
    for (UINT32 r = 0; ok && r < KVM_REGIONS; r++)
        for (UINT32 i = 0; ok && i < KVM_REGION_PIECES; i++) {
            const struct kvm_userspace_memory_region *pc = &g_piece[r][i];
            if (!pc->memory_size) continue;
            const UINT8 *hva = (const UINT8 *)(uintptr_t)pc->userspace_addr;
            if (hva + pc->memory_size <= base || hva >= base + len) continue;   /* 이 VRAM 이 아닌 카드 */
            UINT64 np = pc->memory_size / KVM_PAGE_SIZE;
            if (np > sizeof bm * 8u) { ok = FALSE; break; }
            memset(bm, 0, (np + 63) / 64 * 8);
            struct kvm_dirty_log dl = { .slot = pc->slot, .dirty_bitmap = bm };
            if (ioctl(g_vm_fd, KVM_GET_DIRTY_LOG, &dl) < 0) { ok = FALSE; break; }
            for (UINT64 wi = 0; wi < (np + 63) / 64; wi++)
                for (UINT64 b = bm[wi]; b; b &= b - 1) {
                    const UINT8 *pg = hva + (wi * 64 + (UINT64)__builtin_ctzll(b)) * KVM_PAGE_SIZE;
                    if (pg < base || pg >= base + len) continue;
                    UINT64 k = (UINT64)(pg - base) / KVM_PAGE_SIZE;
                    bits[k >> 3] |= (UINT8)(1u << (k & 7));
                }
            any = TRUE;
        }
    pthread_mutex_unlock(&g_region_mx);
    return ok && any;
}
/* §vbe-dirty — 조각들의 로그를 켜고 끈다 (플래그만 바꿈 — KVM 이 허용하는 유일한 «제자리» 바꿈).  끄면 쓰기 폴트가 사라지고,
 *   켜면 KVM 이 조각 전체를 다시 쓰기 보호한다 (첫 거둠은 켠 뒤의 쓰기만).  렌더 스레드에서 부른다. */
void kvm_backend_vram_log(BOOLEAN on)
{
    if (!vram_dl_on() || g_vm_fd < 0) return;
    pthread_mutex_lock(&g_region_mx);
    if (g_vram_live != on) {
        g_vram_live = on;
        for (UINT32 r = 0; r < KVM_REGIONS; r++)
            for (UINT32 i = 0; i < KVM_REGION_PIECES; i++) {
                struct kvm_userspace_memory_region *pc = &g_piece[r][i];
                if (!pc->memory_size) continue;
                pc->flags = on ? KVM_MEM_LOG_DIRTY_PAGES : 0u;
                if (ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, pc) < 0) perror("KVM_SET_USER_MEMORY_REGION(vram log)");
            }
    }
    pthread_mutex_unlock(&g_region_mx);
}

/* §vd-status-ram — 장치 창의 «한 페이지» 를 읽기 전용 RAM 으로 비추는 전용 슬롯 (KVM 만 · JIT 은 장치 핸들러 그대로).
 *   읽기는 그 RAM 에서 exit 없이 · 쓰기는 MMIO exit 로 장치에 간다.  장치 (Voodoo) 가 사본을 맞게 유지할 책임을 진다.
 *   원하는 상태는 다른 스레드 (Voodoo 타이머) 에서도 «끄기» 로 바뀔 수 있어 원자적으로 적는다 · 적용은 다음 진입 직전. */
#define KVM_ROPAGE_SLOT 420u
static UINT64 g_ropage_want_gpa, g_ropage_gpa;   /* 0 = 없음 */
static void  *g_ropage_want_hva, *g_ropage_hva;
void kvm_backend_ro_page(UINT64 gpa, void *hva)
{
    __atomic_store_n(&g_ropage_want_hva, hva, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ropage_want_gpa, hva ? gpa : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_region_dirty, TRUE, __ATOMIC_RELEASE);
}
static void kvm_apply_ropage(void)
{
    UINT64 gpa = __atomic_load_n(&g_ropage_want_gpa, __ATOMIC_ACQUIRE);
    void  *hva = __atomic_load_n(&g_ropage_want_hva, __ATOMIC_RELAXED);
    if (!gpa) hva = NULL;
    if (gpa == g_ropage_gpa && hva == g_ropage_hva) return;
    if (g_ropage_gpa) {
        struct kvm_userspace_memory_region del = { .slot = KVM_ROPAGE_SLOT };
        ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, &del);
        g_ropage_gpa = 0; g_ropage_hva = NULL;
    }
    if (!gpa) return;
    struct kvm_userspace_memory_region r = {
        .slot = KVM_ROPAGE_SLOT, .flags = KVM_MEM_READONLY,
        .guest_phys_addr = gpa, .memory_size = KVM_PAGE_SIZE, .userspace_addr = (UINT64)(uintptr_t)hva,
    };
    if (ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, &r) < 0) { perror("KVM_SET_USER_MEMORY_REGION(ro-page)"); return; }
    g_ropage_gpa = gpa; g_ropage_hva = hva;
}

static void kvm_apply_region(void)
{
    __atomic_store_n(&g_region_dirty, FALSE, __ATOMIC_RELAXED);
    kvm_apply_ropage();
    /* Tear-downs first: a region moving onto gpa the other one is leaving must not
     * overlap it, even for one ioctl (KVM refuses overlapping slots). */
    for (UINT32 r = 0; r < KVM_REGIONS; r++)
        if (g_region[r].on && !g_region_want[r].on) kvm_apply_region_one(r);
    for (UINT32 r = 0; r < KVM_REGIONS; r++) kvm_apply_region_one(r);
}

/* ================================================================== */
/* FPU marshalling — byte-exact 512-byte fxsave image via KVM_*_XSAVE.   */
/* ================================================================== */
/* KVM_GET_FPU's struct kvm_fpu is a lossy view: it reports MXCSR as 0
 * (instead of the architectural reset 0x1F80) until the SSE state leaves its
 * XSAVE init-state, and KVM_SET_FPU silently drops the MXCSR write entirely
 * (the SSE component is never marked in-use, so XRSTOR never restores it).  It
 * also carries only the abridged tag word.  KVM_GET/SET_XSAVE, by contrast,
 * round-trips the full 512-byte legacy region (x87 image + MXCSR + XMM) byte-
 * for-byte, so we marshal the fxsave image through XSAVE instead. */
static void kvm_fxsave_get(kvm_vcpu_t *k, UINT8 *fx512)
{
    struct kvm_xsave xs;
    memset(&xs, 0, sizeof xs);
    if (ioctl(k->vcpufd, KVM_GET_XSAVE, &xs) < 0) { perror("KVM_GET_XSAVE"); return; }
    memcpy(fx512, xs.region, 512);
}
static void kvm_fxsave_set(kvm_vcpu_t *k, const UINT8 *fx512)
{
    struct kvm_xsave xs;
    memset(&xs, 0, sizeof xs);
    /* GET first to preserve XCOMP_BV / any extended component the guest owns. */
    if (ioctl(k->vcpufd, KVM_GET_XSAVE, &xs) < 0) { perror("KVM_GET_XSAVE"); return; }
    memcpy(xs.region, fx512, 512);
    /* Mark x87 (bit0) + SSE (bit1) in-use so XRSTOR restores the full legacy
     * image — including MXCSR, which a clear SSE bit would leave at init. */
    *(UINT64 *)((UINT8 *)xs.region + 512) |= 0x3;
    k->sync_ok = FALSE;   /* §sync-regs */
    if (ioctl(k->vcpufd, KVM_SET_XSAVE, &xs) < 0) perror("KVM_SET_XSAVE");
}

/* ================================================================== */
/* Snapshot: HWST (VMCB-rebased) exchange-format marshalling            */
/* ================================================================== */

static void kvm_save_hw_state(vcpu_t *v, void *buf)
{
    kvm_vcpu_t *k = KV(v);
    UINT8 *p = (UINT8 *)buf;
    memset(p, 0, HWST_FPU + 512);

    /* Segments (VM_SEG_ES..TR) in HWST order; attrib is already VMCB-encoded. */
    for (int i = VM_SEG_ES; i <= VM_SEG_TR; i++) {
        vm_seg_t s = kvm_get_seg(v, i);
        hwst_seg_t *d = (hwst_seg_t *)(p + HWST_SEG(i));
        d->selector = s.selector; d->attrib = s.attrib;
        d->limit = s.limit; d->base = s.base;
    }
    p[HWST_CPL] = kvm_get_cpl(v);
    *(UINT64 *)(p + HWST_EFER)   = SR(k).efer;
    *(UINT64 *)(p + HWST_CR2)    = SR(k).cr2;
    *(UINT64 *)(p + HWST_CR4)    = SR(k).cr4;
    *(UINT64 *)(p + HWST_CR3)    = SR(k).cr3;
    *(UINT64 *)(p + HWST_CR0)    = SR(k).cr0;
    *(UINT64 *)(p + HWST_DR7)    = kvm_get_dr7(v);
    *(UINT64 *)(p + HWST_DR6)    = kvm_get_dr6(v);
    *(UINT64 *)(p + HWST_RFLAGS) = k->regs.rflags;
    *(UINT64 *)(p + HWST_RIP)    = k->regs.rip;
    *(UINT64 *)(p + HWST_RSP)    = k->regs.rsp;
    *(UINT64 *)(p + HWST_RAX)    = k->regs.rax;

    /* FPU: byte-exact 512-byte fxsave image at HWST_FPU (via XSAVE). */
    kvm_fxsave_get(k, p + HWST_FPU);
}

static void kvm_load_hw_state(vcpu_t *v, const void *buf)
{
    kvm_vcpu_t *k = KV(v);
    const UINT8 *p = (const UINT8 *)buf;

    for (int i = VM_SEG_ES; i <= VM_SEG_TR; i++) {
        const hwst_seg_t *s = (const hwst_seg_t *)(p + HWST_SEG(i));
        vm_seg_t seg = { .selector = s->selector, .attrib = s->attrib,
                         .limit = s->limit, .base = s->base };
        kvm_set_seg(v, i, seg);
    }
    kvm_set_cpl(v, p[HWST_CPL]);
    SR(k).efer = *(const UINT64 *)(p + HWST_EFER);
    SR(k).cr2  = *(const UINT64 *)(p + HWST_CR2);
    SR(k).cr4  = *(const UINT64 *)(p + HWST_CR4);
    SR(k).cr3  = *(const UINT64 *)(p + HWST_CR3);
    SR(k).cr0  = *(const UINT64 *)(p + HWST_CR0);
    k->regs.rflags = *(const UINT64 *)(p + HWST_RFLAGS);
    k->regs.rip    = *(const UINT64 *)(p + HWST_RIP);
    k->regs.rsp    = *(const UINT64 *)(p + HWST_RSP);
    k->regs.rax    = *(const UINT64 *)(p + HWST_RAX);
    k->regs_dirty = k->sregs_dirty = TRUE;

    const UINT8 *fx = p + HWST_FPU;
    /* §fxsave-all-zero — an ALL-ZERO fxsave image is not a machine state, it is a
     * producer that did not fill this field.  Installing it verbatim hands the
     * guest FCW=0 (every FP exception UNMASKED, rounding/precision 0) and a tag
     * word claiming all eight registers hold valid data — a running guest whose
     * VMM does FNSAVE/FRSTOR per task then propagates that into every task it
     * switches.  86Box's writer says so in its own source ("hw[HWST_FPU..+512] =
     * fxsave 이미지.  아직 0"), so every cross-loaded snapshot from that axis
     * carries it.  Substitute the architectural post-FNINIT state instead and say
     * so once — a wrong-but-sane FPU is recoverable, FCW=0 is not. */
    UINT8 fxfix[512];
    {
        BOOLEAN allzero = TRUE;
        for (UINT32 i = 0; i < 512 && allzero; i++) if (fx[i]) allzero = FALSE;
        if (allzero) {
            memset(fxfix, 0, sizeof(fxfix));
            *(UINT16 *)(fxfix + 0)  = 0x037F;      /* FCW — FNINIT default        */
            *(UINT16 *)(fxfix + 2)  = 0x0000;      /* FSW — TOP=0, no exceptions  */
            fxfix[4]                = 0x00;        /* abridged FTW — all EMPTY    */
            *(UINT32 *)(fxfix + 24) = 0x00001F80;  /* MXCSR — SSE default         */
            *(UINT32 *)(fxfix + 28) = 0x0000FFFF;  /* MXCSR_MASK                  */
            serial_printf("[SNAP] ★ fxsave image is all-zero — the writer left it "
                          "unfilled.  Installing the FNINIT default instead "
                          "(FCW=037F, stack empty) — the guest's live x87 values "
                          "are LOST, but FCW=0 would unmask every FP exception.\n");
            fx = fxfix;
        }
    }
    kvm_fxsave_set(k, fx);
    memcpy(k->fxsave, fx, 512);
}

static UINT8 *kvm_fpu_area(vcpu_t *v) { return KV(v)->fxsave; }

/* FPU handoff migration (vm_ops.fpu_load/fpu_store).  On the pivot the live FPU
 * lives in the kernel (kvm_fpu), while the JIT reads/writes the
 * fpu_area buffer (k->fxsave); these marshal between the two at the
 * jit<->backend boundary so each side sees the other's FPU result.  Same
 * marshalling as save/load_hw_state's FPU half, but on k->fxsave directly. */
static void kvm_fpu_load(vcpu_t *v)            /* KVM regs -> fpu_area buffer */
{
    kvm_fxsave_get(KV(v), KV(v)->fxsave);
}
static void kvm_fpu_store(vcpu_t *v)           /* fpu_area buffer -> KVM regs */
{
    kvm_fxsave_set(KV(v), KV(v)->fxsave);
}

/* ================================================================== */
/* Pending event / virtual-IRQ state (snapshot serialization)          */
/* ================================================================== */

/* Surface a VM-RAISED pending injection (an exception the guest CPU raised that
 * KVM queued but has not yet injected) in addition to our own software-queued
 * pend_event.  jit_run's EVENTINJ drain consumes this: an exception yields to
 * a VM step, which injects it at the faulting RIP.  Without it a preempt-cut
 * fallback (KVM_RUN -EINTR between "guest raised the fault" and "KVM injected it")
 * leaves the exception queued in vcpu_events invisibly to jit — jit re-runs
 * the faulting instruction and re-raises it in-jit, then the STALE KVM copy is
 * injected into the wrong (advanced) context on the next vmrun.  Seen as an EMM
 * Win3.1 idle INT 0x28 -> V86 ARPL #UD (vec 6) corruption.  (The SVM/VMX backends read the VMCB
 * EVENTINJ for the same reason; the KVM pivot's software-only pend_event missed
 * it.)  Only the EXCEPTION is surfaced: the drain DELIVERS an EXTINT in-jit and
 * clears only pend_event (not vcpu_events), so surfacing a queued hw interrupt here
 * would double-inject; hw IRQs keep the pic/pend_event + kvm_vmrun deferred-ACK path. */
static void kvm_get_event(vcpu_t *v, vm_event_t *out)
{
    struct kvm_vcpu_events ev;
    if (ioctl(KV(v)->vcpufd, KVM_GET_VCPU_EVENTS, &ev) == 0 && ev.exception.injected) {
        out->valid            = TRUE;
        out->vector           = (UINT8)ev.exception.nr;
        out->kind             = VM_EVENT_KIND_HWEXC;
        out->error_code_valid = ev.exception.has_error_code ? TRUE : FALSE;
        out->error_code       = ev.exception.error_code;
        return;
    }
    *out = KV(v)->pend_event;
}
static void kvm_set_event(vcpu_t *v, const vm_event_t *evt)  { KV(v)->pend_event = *evt; }
static void kvm_get_pending_vintr(vcpu_t *v, vm_vintr_t *o)  { *o = KV(v)->pend_vintr; }
static void kvm_set_pending_vintr(vcpu_t *v, const vm_vintr_t *vi) { KV(v)->pend_vintr = *vi; }

static void kvm_clear_intr_state(vcpu_t *v)
{
    struct kvm_vcpu_events ev;
    if (ioctl(KV(v)->vcpufd, KVM_GET_VCPU_EVENTS, &ev) < 0) return;
    ev.interrupt.shadow = 0;
    ev.flags |= KVM_VCPUEVENT_VALID_SHADOW;
    KV(v)->sync_ok = FALSE;   /* §sync-regs */
    lapic_irqlog('V', ev.interrupt.injected ? ev.interrupt.nr : -1, 2); if (ioctl(KV(v)->vcpufd, KVM_SET_VCPU_EVENTS, &ev) < 0) perror("KVM_SET_VCPU_EVENTS");
}

static BOOLEAN kvm_get_int_shadow(vcpu_t *v)
{
    struct kvm_vcpu_events ev;
    if (ioctl(KV(v)->vcpufd, KVM_GET_VCPU_EVENTS, &ev) < 0) return FALSE;
    return ev.interrupt.shadow != 0;
}
static void kvm_set_int_shadow(vcpu_t *v, BOOLEAN on)
{
    struct kvm_vcpu_events ev;
    if (ioctl(KV(v)->vcpufd, KVM_GET_VCPU_EVENTS, &ev) < 0) return;
    ev.interrupt.shadow = on ? KVM_X86_SHADOW_INT_STI : 0;
    ev.flags |= KVM_VCPUEVENT_VALID_SHADOW;
    KV(v)->sync_ok = FALSE;   /* §sync-regs */
    lapic_irqlog('V', ev.interrupt.injected ? ev.interrupt.nr : -1, 2); if (ioctl(KV(v)->vcpufd, KVM_SET_VCPU_EVENTS, &ev) < 0) perror("KVM_SET_VCPU_EVENTS");
}

/* KVM exposes no flat "control area"; the IRQ-delivery diff oracle degrades. */
static const UINT8 *kvm_ctrl_area(vcpu_t *v, UINTN *len) { (void)v; *len = 0; return NULL; }

/* ================================================================== */
/* vm_ops vtable                                                       */
/* ================================================================== */

static const vm_ops_t kvm_ops = {
    .get_rax = kvm_get_rax, .set_rax = kvm_set_rax,
    .get_rsp = kvm_get_rsp, .set_rsp = kvm_set_rsp,
    .get_rip = kvm_get_rip, .set_rip = kvm_set_rip,
    .get_rflags = kvm_get_rflags, .set_rflags = kvm_set_rflags,
    .get_gpr = kvm_get_gpr, .set_gpr = kvm_set_gpr,
    .get_cr0 = kvm_get_cr0, .set_cr0 = kvm_set_cr0,
    .get_cr3 = kvm_get_cr3, .set_cr3 = kvm_set_cr3,
    .get_cr4 = kvm_get_cr4, .set_cr4 = kvm_set_cr4,
    .get_cr2 = kvm_get_cr2, .set_cr2 = kvm_set_cr2,
    .get_fault_addr = kvm_get_fault_addr,
    .get_seg = kvm_get_seg, .set_seg = kvm_set_seg,
    .get_dr6 = kvm_get_dr6, .set_dr6 = kvm_set_dr6,
    .get_dr7 = kvm_get_dr7, .set_dr7 = kvm_set_dr7,
    .sync_dr = kvm_sync_dr,
    .inject_event = kvm_inject_event,
    .raise_smi = kvm_raise_smi,
    .read_msr = kvm_read_msr,
    .write_msr = kvm_write_msr,
    .msrs_get = kvm_msrs_get,
    .msrs_set = kvm_msrs_set,
    .get_exit_excp_err_code = kvm_get_exit_excp_err_code,
    .vmrun = kvm_vmrun,
    .get_exit_reason = kvm_get_exit_reason,
    .get_exit_excp_vec = kvm_get_exit_excp_vec,
    .get_io_info = kvm_get_io_info,
    .get_npf_info = kvm_get_npf_info,
    .get_mmio_info = kvm_get_mmio_info,
    .complete_mmio_read = kvm_complete_mmio_read,
    .get_msr_info = kvm_get_msr_info,
    .complete_msr = kvm_complete_msr,
    .complete_io_read = kvm_complete_io_read,
    .prime_io_write = kvm_prime_io_write,
    .io_str_buf = kvm_io_str_buf,
    .io_is_string = kvm_io_is_string,
    .io_keep_rax  = TRUE,             /* §io-keep-rax (vm.h) */
    .io_fuse      = kvm_io_fuse,      /* §pit-fuse */
    .flush_pending_io = kvm_flush_pending_io,
    .run_pending_completion = kvm_run_pending_completion,
    .get_raw_exit = kvm_get_raw_exit,
    .enable_host_intr = kvm_enable_host_intr,
    .disable_host_intr = kvm_disable_host_intr,
    .get_intr_vector = kvm_get_intr_vector,
    .save_hw_state = kvm_save_hw_state,
    .load_hw_state = kvm_load_hw_state,
    .fpu_area = kvm_fpu_area,
    .fpu_load = kvm_fpu_load,
    .fpu_store = kvm_fpu_store,
    .backend_id = VM_BACKEND_KVM,
    .set_page_perm = kvm_set_page_perm,
    .remap_page = kvm_remap_page,
    .map_region = kvm_map_region,
    .request_irq_window = kvm_request_irq_window,
    .clear_irq_window = kvm_clear_irq_window,
    .irq_injectable = kvm_irq_injectable,
    .defers_irq_ack = TRUE,   /* async delivery: ACK PIC only on confirmed inject */
    .irq_delivered_vector = kvm_irq_delivered_vector,
    .get_event = kvm_get_event,
    .set_event = kvm_set_event,
    .get_pending_vintr = kvm_get_pending_vintr,
    .set_pending_vintr = kvm_set_pending_vintr,
    .clear_intr_state = kvm_clear_intr_state,
    .get_int_shadow = kvm_get_int_shadow,
    .set_int_shadow = kvm_set_int_shadow,
    .get_cpl = kvm_get_cpl,
    .set_cpl = kvm_set_cpl,
    .seg_db_bit = 10,               /* VMCB-compressed attrib: D/B at bit 10 */
    .seg_attrib_is_hwst = TRUE,     /* segments presented in HWST/VMCB encoding */
    .ctrl_area = kvm_ctrl_area,
};

/* ================================================================== */
/* Setup entry points (called by the host bring-up, not via vm_ops)    */
/* ================================================================== */

/* Deflect the MSRs our model owns to userspace.
 *
 * ★The bitmap is DERIVED from msr_emu_owns(), never hand-listed.  A hand-list
 * is a second copy of the model that silently rots: the table gains a register,
 * the filter does not, and the guest goes back to reading the HOST CPU through
 * KVM — which is precisely how RDMSR 0x8B once handed a period Award BIOS the
 * host's microcode patch level (see msr_emu.c).  Deriving it makes that class
 * of drift impossible.
 *
 * Two deflection sources, both wanted:
 *   FILTER  — the registers we claim.  Needed even for indices KVM knows
 *             (0x79 / 0x8B are architectural on the host too), because knowing
 *             them is exactly what makes KVM answer with the wrong semantics.
 *   UNKNOWN — everything else KVM has no model for.  Behaviour is unchanged
 *             (we reply #GP, as KVM did), but the refusal becomes OUR log line
 *             instead of a kernel one, so the next unmodelled register shows up
 *             in the guest's own trace.
 *
 * Best-effort: an old kernel without KVM_CAP_X86_USER_SPACE_MSR keeps the
 * previous in-kernel behaviour rather than failing to boot. */
static BOOLEAN g_msr_filter_on;
void kvm_backend_msr_filter_refresh(void);
static void kvm_install_msr_filter(void)
{
    if (ioctl(g_kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_X86_USER_SPACE_MSR) <= 0) {
        fprintf(stderr, "kvm: no KVM_CAP_X86_USER_SPACE_MSR — guest MSRs stay "
                        "in-kernel (host semantics; see msr_emu.h)\n");
        return;
    }

    struct kvm_enable_cap cap = { .cap = KVM_CAP_X86_USER_SPACE_MSR };
    cap.args[0] = KVM_MSR_EXIT_REASON_FILTER | KVM_MSR_EXIT_REASON_UNKNOWN;
    if (ioctl(g_vm_fd, KVM_ENABLE_CAP, &cap) < 0) {
        perror("kvm: KVM_ENABLE_CAP X86_USER_SPACE_MSR");
        return;
    }
    g_msr_filter_on = TRUE;
    kvm_backend_msr_filter_refresh();
}

/* The bitmap = what msr_emu owns «now».  Ownership follows the CPU part (C5: the P4 table differs from the P6 one),
 * and the part is chosen after the VM exists (vmm_main: cpuid_select_profile) — so vmm_main calls this again
 * then.  KVM takes a new filter at any time (applied at the next entry). */
void kvm_backend_msr_filter_refresh(void)
{
    if (!g_msr_filter_on) return;

    /* One contiguous range covers the whole P6 block msr_emu models (0x00 ..
     * MSR_EMU_MAX_INDEX).  A 0 bit denies the operation, which is what deflects it
     * to userspace under DEFAULT_ALLOW — so the bitmap starts all-ones and we
     * CLEAR the bits we own. */
    static UINT8 bitmap[(MSR_EMU_MAX_INDEX + 1 + 7) / 8];
    for (UINTN i = 0; i < sizeof bitmap; i++) bitmap[i] = 0xFF;
    UINT32 owned = 0;
    for (UINT32 idx = 0; idx <= MSR_EMU_MAX_INDEX; idx++)
        if (msr_emu_owns(idx)) { bitmap[idx >> 3] &= (UINT8)~(1u << (idx & 7)); owned++; }

    struct kvm_msr_filter f = { .flags = KVM_MSR_FILTER_DEFAULT_ALLOW };
    f.ranges[0].flags  = KVM_MSR_FILTER_READ | KVM_MSR_FILTER_WRITE;
    f.ranges[0].nmsrs  = MSR_EMU_MAX_INDEX + 1;
    f.ranges[0].base   = 0;
    f.ranges[0].bitmap = bitmap;
    if (ioctl(g_vm_fd, KVM_X86_SET_MSR_FILTER, &f) < 0) {
        perror("kvm: KVM_X86_SET_MSR_FILTER");
        return;
    }
    fprintf(stderr, "kvm: %u modelled MSRs deflected to msr_emu "
                    "(+ unknown-MSR exits)\n", owned);
}

/* Open /dev/kvm and create the VM.  Returns 0 on success. */
int kvm_backend_global_init(void)
{
    g_kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (g_kvm_fd < 0) { perror("open /dev/kvm"); return -1; }
    int api = ioctl(g_kvm_fd, KVM_GET_API_VERSION, 0);
    if (api != 12) { fprintf(stderr, "kvm: API version %d (expect 12)\n", api); return -1; }
    g_vm_fd = ioctl(g_kvm_fd, KVM_CREATE_VM, 0);
    if (g_vm_fd < 0) { perror("KVM_CREATE_VM"); return -1; }
    /* Native SMM needs the separate SMM address space (AS1): KVM enters SMM
     * there, so every memslot is mirrored into it (kvm_emit_slot).  Gate on both
     * SMM support and >1 address space; if absent, raise_smi falls back to the
     * software SMM (smm.c). */
    g_smm_as = ioctl(g_kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_X86_SMM) > 0
            && ioctl(g_kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_MULTI_ADDRESS_SPACE) > 1;
    kvm_install_msr_filter();
    /* §simd-cpl3 — KVM's emulation failure at CPL>0 (handle_emulation_failure) queues #UD for the guest and never
     * exits, so §simd-mmio saw only ring-0 accesses.  MEASURED 12-04: Quake 2 (ring 3) on the Voodoo 1 —
     * GLIDE2X.DLL `fstp dword [edi+4]` into the card's MMIO → «invalid instruction» in the guest, where 86Box draws.
     * With this cap every failure exits (and nothing is queued), so ring 3 gets the same treatment as ring 0. */
    if (ioctl(g_kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_EXIT_ON_EMULATION_FAILURE) > 0) {
        struct kvm_enable_cap c = { .cap = KVM_CAP_EXIT_ON_EMULATION_FAILURE };
        c.args[0] = 1;
        if (ioctl(g_vm_fd, KVM_ENABLE_CAP, &c) < 0) perror("kvm: KVM_ENABLE_CAP EXIT_ON_EMULATION_FAILURE");
    } else fprintf(stderr, "kvm: no KVM_CAP_EXIT_ON_EMULATION_FAILURE — ring-3 x87/MMX/SSE MMIO gets #UD (§simd-cpl3)\n");
    {   /* ★§slot-zap (2026-11-22) — KVM 은 기본으로 메모리 슬롯 하나를 지울 때 EPT 를 «통째로» 비운다 (KVM_X86_QUIRK_SLOT_ZAP_ALL —
         *   VFIO 장치의 옛 버그 때문에 켜 둔 quirk).  우리는 슬롯을 자주 바꾼다 — A20 토글 (HMA 슬롯) · VGA 은행 창 · Cirrus 덫 · LFB.
         *   통째로 비우면 게스트가 쓰던 페이지마다 EPT 폴트로 다시 채운다.  quirk 를 끄면 지운 슬롯의 범위만 비운다.
         *   `HV_SLOT_ZAP_ALL=1` 이면 그대로 둔다 (대조축). */
        const char *ez = getenv("HV_SLOT_ZAP_ALL");
        int q = ioctl(g_vm_fd, KVM_CHECK_EXTENSION, KVM_CAP_DISABLE_QUIRKS2);
        BOOLEAN done = FALSE;
        if (q > 0 && (q & (1 << 7)) && !(ez && ez[0] == '1')) {
            struct kvm_enable_cap c = { .cap = KVM_CAP_DISABLE_QUIRKS2 };
            c.args[0] = 1ull << 7;                       /* KVM_X86_QUIRK_SLOT_ZAP_ALL (배포판 사용자 헤더엔 없다) */
            done = ioctl(g_vm_fd, KVM_ENABLE_CAP, &c) == 0;
            if (!done) perror("KVM_CAP_DISABLE_QUIRKS2(SLOT_ZAP_ALL)");
        }
        serial_printf("[kvm] §slot-zap: %a\n", (UINT64)(UINTN)(done ? "슬롯을 지우면 그 범위만 비운다 (SLOT_ZAP_ALL quirk 끔)" : "슬롯을 지우면 EPT 통째 (커널 기본)"));
    }
    {   int off = ioctl(g_kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_COALESCED_MMIO);
        const char *e = getenv("HV_COALESCE");
        g_cm_max = 0;
        if (off > 0 && !(e && e[0] == '0')) {
            g_cm_max = (UINT32)off;   /* 링의 페이지 오프셋 (아래 vCPU mmap 뒤) */
            /* §cl-blt-order — B8000–BBFFF 는 따로 등록한다: Cirrus BitBLT 레지스터 창이 서 있는 동안 그 칸만 뺀다
             *   (cirrus_update_mmio).  KVM 은 해제할 때 그 범위를 «품은» 구역을 통째로 지우므로 한 덩이로 두면 못 뺀다. */
            kvm_backend_coalesce_zone(0xA0000, 0x18000, TRUE);
            kvm_backend_coalesce_zone(0xB8000, 0x04000, TRUE);
            kvm_backend_coalesce_zone(0xBC000, 0x04000, TRUE);
            /* 같은 링의 PIO 구역 — VGA 시퀀서 · 그래픽 제어기 (색인 · 값).  Mode X 가 평면 마스크를 바꾸는 쓰기 (Doom2 19 k/s) 가
             *   창 쓰기와 같은 링에 순서대로 쌓인다.  읽기는 exit (그 전에 비운다).  `HV_COALESCE_PIO=0` 이면 끔. */
            const char *ep = getenv("HV_COALESCE_PIO");
            if (g_cm_max && ioctl(g_kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_COALESCED_PIO) > 0 && !(ep && ep[0] == '0')) {
                /* + DAC 쓰기 색인·값 3C8–3C9 (팔레트 — heretic 28 k/s) · SeaBIOS 디버그 출력 402 (부팅 3 k/s) — 둘 다 쓰기만으로
                 *   게스트에 되돌려 줄 것이 없다 (3C9 읽기 · 3C8 읽기는 exit — 그 전에 비운다). */
                /* + §io-delay (12-11 사용자) — BIOS · DOS 드라이버의 I/O 지연 포트 80h (POST 코드) · E1h: 쓰기 하나가 «ISA 한 사이클
                 *   기다림» 인데 HV 에선 사용자 공간 exit (VMSCAPE IBPB) 라 ~8.7 µs — 실 Award POST 경고음이 HV 520 ms ↔ JIT 80 ms
                 *   (E1h 6 만 번).  링에 쌓고 비울 때 차례대로 처리기에 준다 (80h 의 디버그 장치도 그대로) · 읽기는 exit. */
                /* + §ide-coalesce (12-11 사용자) — IDE 명령 블록 1F0–1F3 · 170–173 (데이터 · 기능 · 섹터 수 · LBA 낮은 바이트).  KVM 은
                 *   `rep outsw` 를 워드마다 exit 로 준다 (INS 와 달리 묶지 않음) → 섹터당 256 exit · Win98 HV 복사 9.5 MB 36 s.  데이터
                 *   쓰기는 버퍼에 쌓일 뿐이고 1F1–1F3 은 레지스터 저장이라 되돌려 줄 것이 없다; 섹터 끝의 상태 전이 · IRQ 는 비울 때 —
                 *   링이 차면 (~170) KVM 이 exit 하고, 남은 꼬리는 ata.c 의 «쓰기 단계 깨움» (§ide-coalesce) 이 비운다.  명령 1F7 · 장치
                 *   1F6 · 읽기는 exit (비운 뒤).  `HV_COALESCE_IDE=0` 이면 뺀다. */
                /*   ★HYBRID 로 시작하면 안 건다: 묶으면 사용자 공간 exit 가 사라져 미터에겐 HV 가 싸 보이고 (커널 안 OUTS exit 는 KVM_RUN
                 *   시간에 묻힌다) 복사 동안 HV 에 머문다 — w98v 9.5 MB 6.33 s → 8.24 s (JIT 4.97 · HV 묶음 8.3).  `HV_COALESCE_IDE=1` = 강제. */
                /* + §rtc-coalesce (12-13) — RTC 색인 70h: 쓰기는 CMOS 색인 (+ 무시하는 NMI 마스크 비트) 저장뿐이라 되돌려 줄 것이 없다;
                 *   이어지는 71h 읽기·쓰기는 exit (그 전에 비운다).  QEMU 도 같다 (mc146818rtc.c memory_region_add_coalescing).
                 *   XP 클럭 = RTC 1 kHz — 틱마다 «70h 쓰기 · 71h 읽기» (C 레지스터) 라 70h 가 초당 ~2 천 사용자 공간 왕복 (VMSCAPE IBPB) 이었다
                 *   (Quake 2 soft 47.9 ↔ QEMU 49.6 fps 의 몫 · BENCH-COMPARISON).  `HV_COALESCE_RTC=0` 이면 뺀다. */
                const char *er = getenv("HV_COALESCE_RTC");
                if (!(er && er[0] == '0')) {
                    struct kvm_coalesced_mmio_zone zr = { .addr = 0x70, .size = 1, .pio = 1 };
                    if (ioctl(g_vm_fd, KVM_REGISTER_COALESCED_MMIO, &zr) < 0) perror("KVM_REGISTER_COALESCED_MMIO(rtc)");
                    else serial_printf("[kvm] §rtc-coalesce: RTC 색인 70h 쓰기 = coalesced\n");
                }
                const char *ei = getenv("HV_COALESCE_IDE");
                extern BOOLEAN vcpu_hybrid_boot(void);
                g_cm_ide = ei && *ei ? ei[0] != '0' : !vcpu_hybrid_boot();
                static const UINT16 pz[][2] = { { 0x3C8, 2 }, { 0x402, 1 }, { 0x80, 1 }, { 0xE1, 1 }, { 0x1F0, 4 }, { 0x170, 4 } };
                for (unsigned i = 0; i < sizeof pz / sizeof pz[0]; i++) {
                    if (!g_cm_ide && (pz[i][0] == 0x1F0 || pz[i][0] == 0x170)) continue;
                    struct kvm_coalesced_mmio_zone zp = { .addr = pz[i][0], .size = pz[i][1], .pio = 1 };
                    if (ioctl(g_vm_fd, KVM_REGISTER_COALESCED_MMIO, &zp) < 0) perror("KVM_REGISTER_COALESCED_MMIO(pio)");
                }
                g_cm_pio = TRUE;   /* 3C4–3C5 · 3CE–3CF 는 조건부 — kvm_cm_seqgc_update (슬롯 다시 짤 때마다) */
            }
        }
        serial_printf("[kvm] §hv-coalesce: %a\n", (UINT64)(UINTN)(g_cm_max ? (g_cm_pio ? (g_cm_ide ? "VGA 창 A0000–BFFFF · 포트 3C8–3C9 · 402 · 80 · E1 · IDE 1F0–1F3 · 170–173 (+ 3C4–3C5 · 3CE–3CF 는 창이 통째로 덫일 때만) 쓰기 = coalesced (exit 없음)" : "VGA 창 A0000–BFFFF · 포트 3C8–3C9 · 402 · 80 · E1 (+ 3C4–3C5 · 3CE–3CF 는 창이 통째로 덫일 때만) 쓰기 = coalesced (exit 없음)") : "VGA 창 A0000–BFFFF 쓰기 = coalesced (exit 없음)") : "끔"));
    }
    {   /* §sync-regs · §gdbg-cache · §iostr-page — exit 한 번에 붙는 우리 ioctl 줄이기 (DESIGN-HV-EXITS §3b).  각각 노브 0 이면 예전 길. */
        const char *e1 = getenv("HV_SYNC_REGS"), *e2 = getenv("HV_GDBG_CACHE"), *e3 = getenv("HV_IOSTR_PAGE"), *e4 = getenv("HV_SYNC_VERIFY");
        int sr = ioctl(g_kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_SYNC_REGS);
        g_sync_regs   = sr > 0 && (sr & (KVM_SYNC_X86_REGS | KVM_SYNC_X86_SREGS)) == (KVM_SYNC_X86_REGS | KVM_SYNC_X86_SREGS)
                        && !(e1 && e1[0] == '0');
        g_sync_verify = g_sync_regs && e4 && e4[0] == '1';
        g_gdbg_cache  = !(e2 && e2[0] == '0');
        g_iostr_page  = !(e3 && e3[0] == '0');
        {   const char *e5 = getenv("HV_SYNC_PUSH"), *e6 = getenv("HV_IOSTR_WALK");
            g_sync_push = g_sync_regs && !(e5 && e5[0] == '0');
            g_iostr_walk = !(e6 && e6[0] == '0'); }
        {   const char *e7 = getenv("HV_SREGS_LAZY");
            g_sregs_lazy = g_sync_regs && !(e7 && e7[0] == '0');
            serial_printf("[kvm] §sregs-lazy %a\n", (UINT64)(UINTN)(g_sregs_lazy ? "켬 (sregs 는 쓸 때 GET_SREGS)" : "끔")); }
        serial_printf("[kvm] §sync-regs %a%a · §gdbg-cache %a · §iostr-page %a · §sync-push %a · §iostr-walk %a\n",
                      (UINT64)(UINTN)(g_sync_regs ? "켬" : "끔"), (UINT64)(UINTN)(g_sync_verify ? " (검증)" : ""),
                      (UINT64)(UINTN)(g_gdbg_cache ? "켬" : "끔"), (UINT64)(UINTN)(g_iostr_page ? "켬" : "끔"),
                      (UINT64)(UINTN)(g_sync_push ? "켬" : "끔"), (UINT64)(UINTN)(g_iostr_walk ? "켬" : "끔"));
    }
    g_vcpu_mmap_size = ioctl(g_kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (g_vcpu_mmap_size < (int)sizeof(struct kvm_run)) {
        fprintf(stderr, "kvm: bad vcpu mmap size %d\n", g_vcpu_mmap_size);
        return -1;
    }
    return 0;
}

/* Register the managed guest-RAM window [0, size) backed by host memory `hva`.
 * Builds the per-page shadow (all PG_RAM initially); the actual KVM slots are
 * emitted lazily on the first vmrun (or kvm_backend_flush_slots()).  This is the
 * memory model set_page_perm/remap_page operate on. */
static BOOLEAN kvm_hv_would_trap(UINT64 gpa, BOOLEAN wr);   /* §hyb-meter — 정의는 아래 */
static void kvm_hvt_rebuild(void);                         /* §hyb-hvt — 정의는 아래 */
int kvm_backend_set_ram(UINT64 size, void *hva)
{
    g_managed_pages = size / KVM_PAGE_SIZE;
    g_hv_would_trap = kvm_hv_would_trap;                 /* §hyb-meter */
    g_hyb_hvt_rebuild = kvm_hvt_rebuild;                 /* §hyb-hvt */
    g_pagemap = (kvm_page_t *)calloc(g_managed_pages, sizeof *g_pagemap);
    if (!g_pagemap) { perror("calloc pagemap"); return -1; }
    for (UINT64 p = 0; p < g_managed_pages; p++) {
        g_pagemap[p].hva  = (UINT8 *)hva + p * KVM_PAGE_SIZE;
        g_pagemap[p].kind = PG_RAM;
    }
    g_slots_dirty = TRUE;
    {   const char *e = getenv("HV_A20_ALIAS");   /* §a20-alias — 별칭 창 H */
        if (size >= 0x110000 && !(e && e[0] == '0')) {
            void *h = mmap(NULL, 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (h != MAP_FAILED && mremap((UINT8 *)hva + 0x100000, 0, 0x10000, MREMAP_MAYMOVE | MREMAP_FIXED, h) != MAP_FAILED) {
                g_hma_h = (UINT8 *)h; g_hma_tgt = (UINT8 *)hva + 0x100000;
            } else perror("§a20-alias mremap");
        }
        serial_printf("[kvm] §a20-alias: %a\n", (UINT64)(UINTN)(g_hma_h ? "HMA 슬롯 = 별칭 창 (A20 토글 = mremap 한 번)" : "끔 (토글 = HMA 슬롯 다시 만들기)"));
    }
    return 0;
}

/* §hyb-meter — «HV 였다면 이 접근이 exit 인가» (지금 장치가 원하는 매핑 기준 — 엔진과 무관하게 장치는 이 백엔드에 매핑을
 *   건다).  LFB 영역 슬롯 (구멍 빼고) · 백킹 있는 RAM/RO 페이지는 KVM 이 바로 처리한다 — exit 없음.  A20 겹침은 무시 (HMA 만). */
static BOOLEAN kvm_hv_would_trap(UINT64 gpa, BOOLEAN wr)
{
    UINT64 page = gpa & ~(UINT64)(KVM_PAGE_SIZE - 1), pn = gpa / KVM_PAGE_SIZE;
    for (UINT32 r = 0; r < KVM_REGIONS; r++) {
        const kvm_region_t *w = &g_region_want[r];
        if (!w->on || page < w->gpa || page >= w->gpa + w->size) continue;
        for (UINT32 i = 0; i < KVM_REGION_HOLES; i++) if (page >= w->hole[i].lo && page < w->hole[i].hi) return TRUE;
        return FALSE;
    }
    if (pn < g_managed_pages) {
        const kvm_page_t *pg = &g_pagemap[pn];
        if (!pg->hva || pg->kind == PG_TRAP) return TRUE;
        return wr && pg->kind == PG_RO;
    }
    for (UINT32 i = 0; i < g_himap_n; i++)
        if (g_himap[i].gpa == page)
            return !g_himap[i].hva || g_himap[i].kind == PG_TRAP || (wr && g_himap[i].kind == PG_RO);
    return TRUE;
}

/* §hvc-zone — the device-registered coalesced zones (kvm_backend_coalesce_zone · §bns-coalesce Voodoo3 CMDFIFO).  The
 * meter's coalesced-page map (g_hyb_hvc) knew only the VGA window: the JIT priced every CMDFIFO store as a 15 µs exit
 * (XP 3D FlowerBox: ~100 000 stores per 100 ms → ~1.5 s of the «HV would take» estimate · 12-01).  The rest of that
 * estimate (status-register polls at e6000000) is D5 by design (DESIGN-HYBRID §5.17). */
#define CM_ZONES 16u
static struct { UINT64 gpa, size; } g_cm_zone[CM_ZONES];
static BOOLEAN cm_zone_has(UINT64 page)
{
    for (UINT32 i = 0; i < CM_ZONES; i++)
        if (g_cm_zone[i].size && page >= g_cm_zone[i].gpa && page < g_cm_zone[i].gpa + g_cm_zone[i].size) return TRUE;
    return FALSE;
}

/* §hyb-hvt — HV 트랩 비트맵 유지 (hyb_meter.h).  계측 판에서만 — 일반 판은 아무것도 안 한다. */
static inline void hvt_set(int rw, UINT64 pn, BOOLEAN v)
{
    UINT32 *w = &g_hyb_hvt[rw][pn >> 5], m = 1u << (pn & 31u);
    if (v) *w |= m; else *w &= ~m;
}
static void hvt_page(UINT64 page)
{
    if (!g_hyb_meter) return;
    UINT64 pn = page / KVM_PAGE_SIZE;
    if (pn >= HYB_HVT_PAGES) return;
    hvt_set(0, pn, kvm_hv_would_trap(page, FALSE));
    {   BOOLEAN tw = kvm_hv_would_trap(page, TRUE);
        BOOLEAN co = tw && g_cm_max && cm_zone_has(page);   /* §hv-coalesce — 쓰기는 링 (exit 아님) */
        hvt_set(1, pn, tw && !co);
        {   UINT32 *w = &g_hyb_hvc[pn >> 5], m = 1u << (pn & 31u); if (co) *w |= m; else *w &= ~m; } }
}
static void hvt_range(UINT64 gpa, UINT64 size)
{
    if (!g_hyb_meter || !size) return;
    for (UINT64 p = gpa & ~(UINT64)(KVM_PAGE_SIZE - 1); p < gpa + size; p += KVM_PAGE_SIZE) hvt_page(p);
}
/* 통째로 — 계측이 켜질 때 한 번.  기본은 «트랩» (매핑 없는 높은 주소) · RAM 창 · LFB 영역 · 높은 별칭만 다시 판정한다. */
static void kvm_hvt_rebuild(void)
{
    memset(g_hyb_hvt, 0xFF, sizeof g_hyb_hvt);
    memset(g_hyb_hvc, 0, sizeof g_hyb_hvc);
    UINT64 lo = g_managed_pages < HYB_HVT_PAGES ? g_managed_pages : HYB_HVT_PAGES;
    for (UINT64 pn = 0; pn < lo; pn++) hvt_page(pn * KVM_PAGE_SIZE);
    for (UINT32 r = 0; r < KVM_REGIONS; r++) if (g_region_want[r].on) hvt_range(g_region_want[r].gpa, g_region_want[r].size);
    for (UINT32 i = 0; i < g_himap_n; i++) hvt_page(g_himap[i].gpa);
    if (g_split) {                                 /* §split-irqchip — LAPIC 접근은 HV 에서 커널 안 (사용자 공간 exit 아님) */
        UINT64 pn = (lapic_base_msr() & 0xFFFFFF000ull) / KVM_PAGE_SIZE;
        if (pn < HYB_HVT_PAGES) { hvt_set(0, pn, FALSE); hvt_set(1, pn, FALSE); }
    }
    serial_printf("[hyb-hvt] HV 트랩 비트맵 다시 만듦 (RAM 창 %lu 페이지)\n", lo);
}

/* Force any pending page-map changes into KVM slots now (otherwise deferred to
 * the next vmrun).  Useful for tests that inspect state without running. */
void kvm_backend_flush_slots(void) { kvm_a20_sync(); if (g_slots_dirty) kvm_rebuild_slots(); if (g_region_dirty) kvm_apply_region(); }

/* Enable/disable hardware dirty-page logging on RAM slots (snapshot support). */
void kvm_backend_enable_dirty_log(BOOLEAN on)
{
    if (g_dirty_log != (on != 0)) { g_dirty_log = (on != 0); g_slots_dirty = TRUE; }
}

/* Is the guest page at `gpa` marked dirty?  Consumes (clears) the kernel's dirty
 * bit for the covering slot as a side effect (KVM_GET_DIRTY_LOG semantics). */
BOOLEAN kvm_backend_page_is_dirty(UINT64 gpa)
{
    for (UINT32 d = 0; d < g_slotdesc_n; d++) {
        kvm_slotdesc_t *sd = &g_slotdesc[d];
        if (sd->kind != PG_RAM) continue;
        if (gpa < sd->gpa || gpa >= sd->gpa + sd->npages * KVM_PAGE_SIZE) continue;
        UINT64 bits = sd->npages;
        UINT64 words = (bits + 63) / 64;
        UINT64 bitmap[64] = {0};
        if (words > 64) words = 64;
        struct kvm_dirty_log dl = { .slot = sd->slot, .dirty_bitmap = bitmap };
        if (ioctl(g_vm_fd, KVM_GET_DIRTY_LOG, &dl) < 0) { perror("KVM_GET_DIRTY_LOG"); return FALSE; }
        UINT64 idx = (gpa - sd->gpa) / KVM_PAGE_SIZE;
        return (bitmap[idx / 64] >> (idx % 64)) & 1;
    }
    return FALSE;
}

/* Reset every managed page back to plain RWX RAM with its original backing.
 * For test isolation between dev-box scenarios. */
void kvm_backend_reset_perms(void *hva)
{
    for (UINT64 p = 0; p < g_managed_pages; p++) {
        g_pagemap[p].hva  = (UINT8 *)hva + p * KVM_PAGE_SIZE;
        g_pagemap[p].kind = PG_RAM;
    }
    g_slots_dirty = TRUE;
}

/* §kexit-stat (12-05) — HV vCPU 의 KVM 통계 (KVM_GET_STATS_FD): 커널 안에서 끝나는 exit 까지 센 «exits» 와 «pf_taken» (NPT 폴트 등).
 *   우리 계수 (사용자 공간 exit) 에 안 잡히는 커널 안 일이 KVM_RUN 시간을 먹는 구간을 가려내려고 (hyb_meter.c §cexit-meas). */
static int g_kst_fd = -1;
static UINT64 g_kst_data, g_kst_off[3] = { ~0ull, ~0ull, ~0ull };

/* §kstat-dump (12-10) — 노브 `KSTAT_PERIOD=<초>`: vCPU 의 누적 KVM 통계 (단일 값 전부 · exits · io_exits · mmio_exits ·
 *   irq_window_exits · halt_exits · pf_taken …) 를 그 주기로 `[kstat] t=<호스트 단조 s> 이름=값 …` 한 줄로 찍는다.
 *   QEMU 의 QMP query-stats (같은 KVM 통계 fd) 와 같은 잣대로 exit 을 이유별로 맞대려고 (대조 벤치 조사 H1 ·
 *   docs/cpu/BENCH-COMPARISON.md §8).  별도 스레드가 pread 만 한다 — vCPU 경로에는 아무것도 안 더한다
 *   (스레드는 cpu_pin 지킴이가 vCPU 밖 코어로 옮긴다).  값은 누적이라 구간은 두 줄의 차로 낸다. */
#define KST_MAX 64
static UINT32 g_kd_n;
static UINT64 g_kd_off[KST_MAX];
static char   g_kd_name[KST_MAX][48];
/* the VM's own gauges (pages_4k · pages_2m — how much of the guest's memory the nested page tables map with large pages) */
static int vm_pages_dump(char *out, int cap)
{
    static int fd = -2; static UINT64 off[2]; static const char *const nm[2] = { "pages_4k", "pages_2m" };
    if (fd == -2) {
        struct kvm_stats_header h;
        fd = ioctl(g_vm_fd, KVM_GET_STATS_FD, NULL);
        if (fd >= 0 && pread(fd, &h, sizeof h, 0) == (ssize_t)sizeof h) {
            const size_t dsz = sizeof(struct kvm_stats_desc) + h.name_size;
            UINT8 *d = (UINT8 *)malloc(dsz * h.num_desc);
            if (d && pread(fd, d, dsz * h.num_desc, h.desc_offset) > 0)
                for (UINT32 i = 0; i < h.num_desc; i++) {
                    const struct kvm_stats_desc *s = (const struct kvm_stats_desc *)(d + i * dsz);
                    for (int k = 0; k < 2; k++) if (!strcmp(s->name, nm[k])) off[k] = h.data_offset + s->offset;
                }
            free(d);
        }
    }
    int n = 0;
    for (int k = 0; k < 2; k++) {
        UINT64 v;
        if (fd >= 0 && off[k] && pread(fd, &v, sizeof v, (off_t)off[k]) == (ssize_t)sizeof v)
            n += snprintf(out + n, cap - n, " %s=%llu", nm[k], (unsigned long long)v);
    }
    return n;
}
static void *kst_dump_thread(void *arg)
{
    static char line[KST_MAX * 64 + 4096];
    (void)arg;
    for (;;) {
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        int n = snprintf(line, sizeof line, "[kstat] t=%ld.%03ld", (long)ts.tv_sec, ts.tv_nsec / 1000000);
        for (UINT32 i = 0; i < g_kd_n && n < (int)sizeof line - 80; i++) {
            UINT64 v = 0;
            if (pread(g_kst_fd, &v, sizeof v, (off_t)(g_kst_data + g_kd_off[i])) != (ssize_t)sizeof v) continue;
            n += snprintf(line + n, sizeof line - n, " %s=%llu", g_kd_name[i], (unsigned long long)v);
        }
        n += vm_pages_dump(line + n, (int)(sizeof line) - n);
        n += snprintf(line + n, sizeof line - n, " sregs_fetch=%llu", (unsigned long long)g_sregs_fetch);   /* §sregs-lazy · 누적 */
        n += snprintf(line + n, sizeof line - n, " inj=");
        for (int vv = 0; vv < 256 && n < (int)sizeof line - 24; vv++)
            if (g_kd_inj[vv]) n += snprintf(line + n, sizeof line - n, "%x:%u,", vv, g_kd_inj[vv]);
        { extern int timer_dbg_dump(char *, int), timer_kick_dump(char *, int);
          n += snprintf(line + n, sizeof line - n, " bspq="); n += timer_dbg_dump(line + n, (int)(sizeof line) - n);
          n += snprintf(line + n, sizeof line - n, " kick="); n += timer_kick_dump(line + n, (int)(sizeof line) - n);
          /* io 포트 · MMIO 주소 — 이 구간의 수 · 많은 순 12 개씩 (찍은 뒤 비운다 · 진단용이라 경합은 무시) */
          n += snprintf(line + n, sizeof line - n, " port=");
          {   int top[12]; for (int t = 0; t < 12; t++) top[t] = -1;
              for (int pt = 0; pt < 65536; pt++) {
                  if (!g_kd_port[pt]) continue;
                  for (int t = 0; t < 12; t++)
                      if (top[t] < 0 || g_kd_port[pt] > g_kd_port[top[t]]) { for (int u = 11; u > t; u--) top[u] = top[u - 1]; top[t] = pt; break; }
              }
              for (int t = 0; t < 12 && top[t] >= 0; t++) n += snprintf(line + n, sizeof line - n, "%x:%u,", top[t], g_kd_port[top[t]]); }
          n += snprintf(line + n, sizeof line - n, " mm=");
          {   int top[12]; for (int t = 0; t < 12; t++) top[t] = -1;
              for (int h = 0; h < KD_MM; h++) {
                  if (!g_kd_mm_n[h]) continue;
                  for (int t = 0; t < 12; t++)
                      if (top[t] < 0 || g_kd_mm_n[h] > g_kd_mm_n[top[t]]) { for (int u = 11; u > t; u--) top[u] = top[u - 1]; top[t] = h; break; }
              }
              for (int t = 0; t < 12 && top[t] >= 0; t++)
                  n += snprintf(line + n, sizeof line - n, "%llx%s:%u,", (unsigned long long)(g_kd_mm_a[top[t]] & ~1ull),
                                (g_kd_mm_a[top[t]] & 1) ? "w" : "r", g_kd_mm_n[top[t]]); }
          memset(g_kd_port, 0, sizeof g_kd_port); memset(g_kd_mm_n, 0, sizeof g_kd_mm_n); }
        serial_printf("%a\n", line);
        sleep(g_kd_period);
    }
    return NULL;
}
static void kst_dump_start(const struct kvm_stats_header *h, const UINT8 *d, size_t dsz)
{
    const char *e = getenv("KSTAT_PERIOD");
    if (!e || atoi(e) <= 0) return;
    g_kd_period = (UINT32)atoi(e);
    { extern volatile int g_kstat_on; g_kstat_on = 1; }
    for (UINT32 i = 0; i < h->num_desc && g_kd_n < KST_MAX; i++) {
        const struct kvm_stats_desc *s = (const struct kvm_stats_desc *)(d + i * dsz);
        if ((s->flags & KVM_STATS_TYPE_MASK) != KVM_STATS_TYPE_CUMULATIVE || s->size != 1) continue;
        g_kd_off[g_kd_n] = s->offset;
        snprintf(g_kd_name[g_kd_n], sizeof g_kd_name[0], "%s", s->name);
        g_kd_n++;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, kst_dump_thread, NULL) == 0) pthread_detach(t);
    serial_printf("[kstat] %u 개 누적 통계를 %u s 마다 찍는다 (KSTAT_PERIOD)\n", (UINT64)g_kd_n, (UINT64)g_kd_period);
}
static void kst_init(int vcpufd)
{
    { const char *e = getenv("HV_RIPSAMP"); if (e && *e) g_rs_f = fopen(e, "w"); }   /* §hv-ripsamp */
    int fd = ioctl(vcpufd, KVM_GET_STATS_FD, NULL);
    if (fd < 0) return;
    struct kvm_stats_header h;
    if (pread(fd, &h, sizeof h, 0) != (ssize_t)sizeof h) { close(fd); return; }
    size_t dsz = sizeof(struct kvm_stats_desc) + h.name_size;
    UINT8 *d = (UINT8 *)malloc(dsz * h.num_desc);
    if (!d || pread(fd, d, dsz * h.num_desc, h.desc_offset) < 0) { free(d); close(fd); return; }
    for (UINT32 i = 0; i < h.num_desc; i++) {
        const struct kvm_stats_desc *s = (const struct kvm_stats_desc *)(d + i * dsz);
        if (!strcmp(s->name, "exits"))    g_kst_off[0] = s->offset;
        if (!strcmp(s->name, "pf_taken")) g_kst_off[1] = s->offset;
        if (!strcmp(s->name, "irq_injections")) g_kst_off[2] = s->offset;       /* §kpit-floor */
        if (!strcmp(s->name, "halt_wait_ns"))          g_kst_halt_off[0] = s->offset;   /* §split-irqchip */
        if (!strcmp(s->name, "halt_poll_success_ns"))  g_kst_halt_off[1] = s->offset;
        if (!strcmp(s->name, "halt_poll_fail_ns"))     g_kst_halt_off[2] = s->offset;
    }
    g_kst_data = h.data_offset; g_kst_fd = fd;
    kst_dump_start(&h, d, dsz);
    free(d);
}
/* 0 = exits (커널 안 포함 전부) · 1 = pf_taken · 2 = irq_injections (벡터 전부 · 다시 넣은 것도 셈 = 배달 수의 위쪽 한계).  못 읽으면 0. */
UINT64 kvm_backend_kstat(int which)
{
    UINT64 v = 0;
    if (g_kst_fd < 0 || which < 0 || which > 2 || g_kst_off[which] == ~0ull) return 0;
    if (pread(g_kst_fd, &v, sizeof v, (off_t)(g_kst_data + g_kst_off[which])) != (ssize_t)sizeof v) return 0;
    return v;
}

UINT64 kvm_backend_halt_ns(void)
{
    UINT64 sum = 0;
    if (g_kst_fd < 0) return 0;
    for (int i = 0; i < 3; i++) {
        UINT64 v = 0;
        if (g_kst_halt_off[i] == ~0ull) continue;
        if (pread(g_kst_fd, &v, sizeof v, (off_t)(g_kst_data + g_kst_halt_off[i])) == (ssize_t)sizeof v) sum += v;
    }
    return sum;
}

/* ★§avic-off (12-16 · bench-results/20261216-blkreq) — 로컬 APIC 을 커널이 쥔 머신에서 AMD AVIC 을 막는다.  AVIC 이면 TPR 접근이
 *   exit 를 안 내서 §vapic 이 패치할 명령을 못 보고, 32 비트 XP 의 파일 지우기가 31 ↔ 20 ms · 되풀이 복사가 185 ↔ 151-166 ms 로 느리다
 *   (QEMU 도 kernel_irqchip=split 이면 같은 느림 · 기본 구성은 커널 PIT 재주입이 AVIC 을 막는다).
 *   KVM 은 VM 하나의 AVIC 을 끄는 스위치를 주지 않는다 — SynIC SINT 에 auto-EOI 가 하나라도 있으면 막는 것 (APICV_INHIBIT_REASON_HYPERV)
 *   을 쓴다.  벡터 1Fh = 예외 자리라 게스트의 인터럽트와 안 겹친다 · Hyper-V CPUID 를 안 주므로 게스트는 이 MSR 을 못 본다.
 *   Intel (APICv) 은 재지 않아 그대로 둔다.  `HV_AVIC=1` = 예전 (막지 않음). */
static void kvm_avic_inhibit(int vcpufd)
{
#if defined(__x86_64__) && defined(KVM_CAP_HYPERV_SYNIC)
    const char *e = getenv("HV_AVIC");
    if (e && *e == '1') { serial_printf("[kvm] §avic-off: 안 막음 (HV_AVIC=1)\n"); return; }
    UINT32 a = 0, b = 0, c = 0, d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (b != 0x68747541u) return;                              /* "Auth"enticAMD */
    struct kvm_enable_cap cap = { .cap = KVM_CAP_HYPERV_SYNIC };
    struct { struct kvm_msrs h; struct kvm_msr_entry e[1]; } m = { .h = { .nmsrs = 1 } };
    m.e[0].index = 0x40000090u;                                /* HV_X64_MSR_SINT0 */
    m.e[0].data  = (1ull << 17) | 0x1Fu;                       /* auto-EOI · vector 1Fh */
    const BOOLEAN ok = ioctl(vcpufd, KVM_ENABLE_CAP, &cap) == 0 && ioctl(vcpufd, KVM_SET_MSRS, &m) == 1;
    serial_printf("[kvm] §avic-off: %a\n", ok ? "AVIC 막음 (TPR = §vapic 패치)" : "★AVIC 을 못 막음 — 이 커널에 SynIC 이 없다");
#else
    (void)vcpufd;
#endif
}

/* Create a vCPU, wire it to `v`, and put it in 16-bit real mode at cs:ip.
 * Allocates the kvm_vcpu_t backend and points v->backend at it. */
int kvm_backend_create_vcpu(vcpu_t *v, UINT16 cs_sel, UINT64 cs_base, UINT64 ip)
{
    static int next_vcpu_id = 0;
    kvm_vcpu_t *storage = (kvm_vcpu_t *)calloc(1, sizeof *storage);
    if (!storage) { perror("calloc kvm_vcpu_t"); return -1; }
    if (next_vcpu_id == 0) kvm_split_setup();                 /* §split-irqchip — vCPU 보다 먼저 */
    if (next_vcpu_id == 0) kvm_kirq_setup();                  /* §kirq — 이것도 vCPU 보다 먼저 */
    storage->vcpufd = ioctl(g_vm_fd, KVM_CREATE_VCPU, next_vcpu_id++);
    if (storage->vcpufd < 0) { perror("KVM_CREATE_VCPU"); return -1; }
    if (g_split) {                                             /* §vapic — 커널 LAPIC 의 TPR 접근을 알려 받는다 (패치할 명령) */
        struct kvm_tpr_access_ctl tc = { .enabled = 1 };
        if (ioctl(storage->vcpufd, KVM_TPR_ACCESS_REPORTING, &tc) < 0) perror("KVM_TPR_ACCESS_REPORTING");
        if (next_vcpu_id == 1) kvm_avic_inhibit(storage->vcpufd);
    }
    if (g_kst_fd < 0) kst_init(storage->vcpufd);   /* §kexit-stat — BSP */
    storage->run_size = g_vcpu_mmap_size;
    storage->run = mmap(NULL, g_vcpu_mmap_size, PROT_READ | PROT_WRITE,
                        MAP_SHARED, storage->vcpufd, 0);
    if (storage->run == MAP_FAILED) { perror("mmap kvm_run"); return -1; }
    if (g_cm_max && !g_cm_ring) {
        long pg = sysconf(_SC_PAGESIZE);
        g_cm_ring = (struct kvm_coalesced_mmio_ring *)((char *)storage->run + (long)g_cm_max * pg);
        g_cm_max = (UINT32)((pg - sizeof(struct kvm_coalesced_mmio_ring)) / sizeof(struct kvm_coalesced_mmio));
    }

    v->ops = &kvm_ops;
    v->backend = storage;
    storage->pub = v;
    if (g_sync_regs) storage->run->kvm_valid_regs = KVM_SYNC_X86_REGS | (g_sregs_lazy ? 0 : KVM_SYNC_X86_SREGS);   /* §sync-regs · §sregs-lazy */

    /* Empty KVM_RUN signal mask (§2.4 step 2): block nothing during guest
     * execution, so the preemption signal — blocked in the thread's normal mask
     * (timer_timerfd.c) — becomes deliverable on KVM_RUN entry.  A signal that
     * arrived just before entry is thus honored (returns -EINTR) with no race
     * window; timer_hw_consume_preempt() then dequeues it. */
    { struct { struct kvm_signal_mask hdr; UINT8 set[8]; } sm;
      memset(&sm, 0, sizeof sm); sm.hdr.len = sizeof sm.set;
      if (ioctl(storage->vcpufd, KVM_SET_SIGNAL_MASK, &sm) < 0)
          perror("KVM_SET_SIGNAL_MASK"); }

    kvm_gtsc_bind(storage);

    /* CPUID is programmed separately via kvm_backend_set_cpuid (the guest side
     * owns the table content), which the VMM calls right after this returns. */

    /* Initialize real-mode register state. */
    kvm_pull_regs(storage);
    SR(storage).cs.selector = cs_sel;
    SR(storage).cs.base     = cs_base;
    SR(storage).cs.limit    = 0xFFFF;
    SR(storage).cs.s = 1; SR(storage).cs.type = 0xB; SR(storage).cs.present = 1;
    storage->regs.rip    = ip;
    storage->regs.rflags = 0x2;        /* reserved bit set, IF=0 */
    storage->regs_dirty = storage->sregs_dirty = TRUE;
    kvm_push_regs(storage);

    /* Arm the hardware debug registers (§hw-trap — no-op unless TRAP has hwatch/hrwatch/hexec). */
    kvm_watch_arm(storage);
    return 0;
}

/* AMD Zen VME erratum (OS/2 Museum "VME Broken on AMD Ryzen"): on AMD family
 * 0x17 (Zen/Zen+/Zen2), a software `INT n` executed in virtual-8086 mode with
 * CR4.VME set MISBEHAVES when the vector is redirected via the TSS interrupt-
 * redirection bitmap — the interrupt goes to the wrong place, immediately
 * crashing/triple-faulting 32-bit guests that run 16-bit V86 code (Win3.x/9x
 * enhanced mode, EMM386-with-VME).  It is a physical-CPU microcode defect —
 * reproducible under bare QEMU/KVM too, never on TCG/Bochs — that AMD fixed via
 * AGESA microcode; on hosts stuck at an unpatched level (and Raven Ridge, whose
 * fix is not in the distributable amd64-microcode package at all) the only
 * software remedy is to hide VME from the guest so it never sets CR4.VME and
 * falls back to the classic ring-0 V86 monitor (correct, just slower).
 *
 * We therefore mask CPUID.1.EDX.VME (bit 1) whenever the host is an affected
 * AMD family-0x17 part.  This function only ANSWERS the host-capability question
 * — it deliberately does not apply the mask.  Applying it here (in the KVM push
 * layer) is what the code used to do, and it silently broke the one invariant
 * guest/cpuid exists to hold: the KVM table would clear VME while the
 * JIT's own table kept it, so on a Zen host the two execution engines
 * presented DIFFERENT CPUs to the same guest (measured 2026-08-05: a period Award
 * BIOS then found its stored DMI stale on every HV boot and reprogrammed the
 * flash, and any jit-vs-HV comparison on this host was silently carrying an
 * extra degree of freedom).  The mask now lives at the single point both legs
 * resolve through — cpuid.c's host_masked_edx() — and this is its input.
 *
 * KVM_FORCE_VME=1 overrides the mask (e.g. to run the tcpuvme VME oracle on a
 * known-good/patched host, or to reproduce the erratum).  The result is cached
 * and the notice printed once, since both legs now query this. */
int kvm_host_needs_vme_mask(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;
    cached = 0;
    do {
        if (getenv("KVM_FORCE_VME")) break;   /* override: keep VME regardless */
        unsigned a, b, c, d;
        if (!__get_cpuid(0, &a, &b, &c, &d)) break;
        if (!(b == 0x68747541 && d == 0x69746E65 && c == 0x444D4163)) break; /* not "AuthenticAMD" */
        if (!__get_cpuid(1, &a, &b, &c, &d)) break;
        unsigned base_fam = (a >> 8) & 0xF;
        unsigned fam = base_fam + (base_fam == 0xF ? ((a >> 20) & 0xFF) : 0);
        cached = (fam == 0x17);   /* Zen / Zen+ / Zen2 — the AMD V86+VME redirect erratum family */
    } while (0);
    if (cached)
        fprintf(stderr, "kvm: AMD Zen VME erratum host — masking guest CPUID.1.EDX.VME on BOTH "
                        "engines (guests fall back to classic V86; KVM_FORCE_VME=1 to override)\n");
    return cached;
}

/* Program the guest-visible CPUID from a caller-supplied table.  The content is
 * the guest side's business (period-correct leaves, see guest/cpuid); this only
 * knows how to feed KVM_SET_CPUID2.
 *
 * Before that, quiesce KVM's APIC-base CPUID quirk: KVM force-sets leaf-1 EDX
 * APIC from the APIC-base MSR's enable bit (__kvm_update_cpuid_runtime), whose
 * reset value is enabled.  Left set it would (a) re-add a LAPIC bit the supplied
 * table may clear, re-diverging from the JIT, and (b) make SeaBIOS
 * smp_scan() read the unbacked LAPIC MMIO at 0xFEE000F0 (→ NPF).  We model no
 * LAPIC, so clear the enable bit BEFORE KVM_SET_CPUID2 so the runtime CPUID
 * update sees no LAPIC. */
void kvm_backend_set_cpuid(vcpu_t *v, const kvm_cpuid_spec_t *table, UINT32 count)
{
    int vcpufd = KV(v)->vcpufd;

    UINT8 mbuf[sizeof(struct kvm_msrs) + sizeof(struct kvm_msr_entry)];
    struct kvm_msrs *m = (struct kvm_msrs *)mbuf;
    memset(mbuf, 0, sizeof mbuf);
    m->nmsrs = 1; m->entries[0].index = 0x1B;       /* MSR_IA32_APIC_BASE */
    if (ioctl(vcpufd, KVM_GET_MSRS, m) == 1) {
        m->entries[0].data &= ~0x800ull;            /* clear xAPIC global enable (bit 11) */
        if (ioctl(vcpufd, KVM_SET_MSRS, m) < 0)
            perror("KVM_SET_MSRS apic_base");
    }

    UINT8 buf[sizeof(struct kvm_cpuid2) + 64 * sizeof(struct kvm_cpuid_entry2)];
    struct kvm_cpuid2 *cpuid = (struct kvm_cpuid2 *)buf;
    memset(buf, 0, sizeof buf);
    if (count > 64) count = 64;
    cpuid->nent = count;
    /* Pushed verbatim.  Host-capability adaptation (the Zen VME mask) is already
     * baked into the table by the caller, so KVM and the JIT cannot drift. */
    for (UINT32 i = 0; i < count; i++) {
        cpuid->entries[i].function = table[i].function;
        cpuid->entries[i].index    = table[i].index;
        cpuid->entries[i].flags    = table[i].flags;   /* 0 = index not significant */
        cpuid->entries[i].eax      = table[i].eax;
        cpuid->entries[i].ebx      = table[i].ebx;
        cpuid->entries[i].ecx      = table[i].ecx;
        cpuid->entries[i].edx      = table[i].edx;
    }
    if (ioctl(vcpufd, KVM_SET_CPUID2, cpuid) < 0)
        perror("KVM_SET_CPUID2");
}

const vm_ops_t *kvm_backend_ops(void) { return &kvm_ops; }

/* §hv-coalesce — 링을 순서대로 비운다 (vCPU 스레드 · KVM_RUN 밖).  항목 = 쓰기 하나 (len 1·2·4·8). */
void kvm_coalesced_drain(vcpu_t *v)
{
    extern void vcpu_mmio_write_raw(UINT32 gpa, UINT32 len, const UINT8 *data);
    extern void vcpu_pio_write_raw(vcpu_t *v, UINT16 port, UINT32 len, const UINT8 *data);
    struct kvm_coalesced_mmio_ring *r = g_cm_ring;
    if (!r) return;
    UINT32 first = r->first;
    UINT32 last = __atomic_load_n(&r->last, __ATOMIC_ACQUIRE);
    while (first != last) {
        struct kvm_coalesced_mmio *m = &r->coalesced_mmio[first];
        if (m->pio) vcpu_pio_write_raw(v, (UINT16)m->phys_addr, m->len, m->data);
        else        vcpu_mmio_write_raw((UINT32)m->phys_addr, m->len, m->data);
        g_cm_n++;
        first = (first + 1u) % g_cm_max;
        __atomic_store_n(&r->first, first, __ATOMIC_RELEASE);
        last = __atomic_load_n(&r->last, __ATOMIC_ACQUIRE);
    }
}
UINT64 kvm_coalesced_count(void) { return g_cm_n; }
/* §whpx-ramfifo on KVM too (사용자 12-08) — the CMDFIFO stays RAM: the coalesced ring (the carve) still traps into the
 * kernel on every store (XP xpwork HV_ONLY 6.6 M stores · busy 11.0 → 7.4 s · HYBRID 12.0 → 8.7 s).  OSA_RAMFIFO=0 = the carve. */
BOOLEAN kvm_backend_ram_cmdfifo(void)
{
    const char *e = getenv("OSA_RAMFIFO");
    return !(e && e[0] == '0');
}
/* §bell-ioev — a 4-byte write of `val` at `gpa` by a guest running on KVM signals `fd` inside the kernel: no exit to us.
 * (A guest on the JIT reaches the device's own handler as before.)  FALSE = the kernel refused: the write keeps exiting. */
BOOLEAN kvm_backend_ioeventfd(UINT64 gpa, UINT32 val, int fd, BOOLEAN on)
{
    if (g_vm_fd < 0 || fd < 0) return FALSE;
    struct kvm_ioeventfd e = { .datamatch = val, .addr = gpa, .len = 4, .fd = fd,
                               .flags = KVM_IOEVENTFD_FLAG_DATAMATCH | (on ? 0u : KVM_IOEVENTFD_FLAG_DEASSIGN) };
    if (ioctl(g_vm_fd, KVM_IOEVENTFD, &e) < 0) { perror("KVM_IOEVENTFD"); return FALSE; }
    return TRUE;
}
void kvm_backend_coalesce_zone(UINT64 gpa, UINT32 size, BOOLEAN on)
{
    if (!g_cm_max || g_vm_fd < 0 || !size) return;
    struct kvm_coalesced_mmio_zone z = { .addr = gpa, .size = size };
    if (ioctl(g_vm_fd, on ? KVM_REGISTER_COALESCED_MMIO : KVM_UNREGISTER_COALESCED_MMIO, &z) < 0) {
        perror("KVM_(UN)REGISTER_COALESCED_MMIO(zone)");
        return;
    }
    /* §hvc-zone — keep the meter's coalesced-page map in step */
    UINT32 i;
    if (on) {
        for (i = 0; i < CM_ZONES && g_cm_zone[i].size; i++) ;
        if (i < CM_ZONES) { g_cm_zone[i].gpa = gpa; g_cm_zone[i].size = size; }
        else serial_printf("[kvm] §hvc-zone: 구역 칸 %u 개가 다 참 — %x 는 계측에 안 들어감\n", (UINT64)CM_ZONES, gpa);
    } else {
        for (i = 0; i < CM_ZONES; i++)
            if (g_cm_zone[i].size && g_cm_zone[i].gpa == gpa && g_cm_zone[i].size == size) { g_cm_zone[i].size = 0; break; }
    }
    hvt_range(gpa, size);
}
BOOLEAN kvm_coalesced_pio_port(UINT16 p) { return g_cm_pio && ((g_cm_seqgc && ((p >= 0x3C4 && p <= 0x3C5) || (p >= 0x3CE && p <= 0x3CF))) || (p >= 0x3C8 && p <= 0x3C9) || p == 0x402 || p == 0x80 || p == 0xE1); }
/* §ide-coalesce — IDE 데이터 포트가 링에 묶였나 (ata.c 의 쓰기 단계 깨움).  HYBRID 미터 목록 (kvm_coalesced_pio_port) 엔 안 넣는다 —
 *   HYBRID 시작이면 애초에 안 묶는다 (위 등록 자리). */
BOOLEAN kvm_coalesced_ide(void) { return g_cm_pio && g_cm_ide; }
/* §ide-coalesce — 링에 아직 안 비운 쓰기가 있나 (다른 스레드에서 읽어도 된다 · 원자 읽기) */
BOOLEAN kvm_coalesced_pending(void)
{
    struct kvm_coalesced_mmio_ring *r = g_cm_ring;
    return r && __atomic_load_n(&r->first, __ATOMIC_ACQUIRE) != __atomic_load_n(&r->last, __ATOMIC_ACQUIRE);
}
static void kvm_cm_seqgc_update(void)
{
    extern BOOLEAN vga_card_is_cirrus(void);
    BOOLEAN want = !vga_card_is_cirrus();
    for (UINT32 h = 0; want && h < g_have_n; h++)
        if (!g_have[h].smram && g_have[h].gpa < 0xC0000 && g_have[h].gpa + g_have[h].size > 0xA0000) want = FALSE;   /* 창에 RAM 매핑 */
    if (want == g_cm_seqgc) return;
    static const UINT16 pz[][2] = { { 0x3C4, 2 }, { 0x3CE, 2 } };
    for (unsigned i = 0; i < 2; i++) {
        struct kvm_coalesced_mmio_zone zp = { .addr = pz[i][0], .size = pz[i][1], .pio = 1 };
        if (ioctl(g_vm_fd, want ? KVM_REGISTER_COALESCED_MMIO : KVM_UNREGISTER_COALESCED_MMIO, &zp) < 0) perror("KVM_(UN)REGISTER_COALESCED_MMIO(3C4/3CE)");
    }
    g_cm_seqgc = want;
}
