/*
 * smm.c — System Management Mode emulation.
 *
 * Handles SMI# entry (register save, SMRAM overlay, jump to entry point)
 * and RSM exit (register restore, overlay deactivation).
 *
 * Memory model:
 *   - SMRAM content = main DRAM at guest_mem_base + 0xA0000 (always present)
 *   - Default state: 0xA0000-0xBFFFF mapped to VGA VRAM via EPT/NPT
 *   - SMRAM active: 0xA0000-0xBFFFF remapped to DRAM
 *   - On RSM: restored to whatever mapping was active before SMM entry
 *
 * References:
 *   Bochs cpu/smm.cc (non-x86_64 smram_map, smram_save_state, smram_restore_state)
 *   Intel SDM Vol.3 Ch.34
 */

#include <stdlib.h>
#include "guest/smm.h"
#include "guest/vga/vga_state.h"
#include "guest/command.h"
#include "guest/cpu/x86/jit/jit_engine.h"       /* jit_is_executing — SMI backend gate */
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "guest/debug/blkring.h"   /* §snap-at-event — 사건 지점의 블록 흐름 */
#include "guest/debug/trap.h"      /* §1.1 — SMI 감지 시 TRAP=smi 행동 */
#include "fs/meta.h"        /* meta_write / meta_read — SMM 은 스트리밍 페이로드다 */

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

static BOOLEAN in_smm;
static BOOLEAN overlay_active;
static UINT32  smbase = SMM_DEFAULT_SMBASE;

/* SMBASE lives in TWO places, and they must not drift apart.
 *
 * This file owns it for the software SMM path (the JIT/JIT engine).  The
 * hardware path has its own copy inside the backend — KVM keeps
 * vcpu->arch.smbase and uses it to place the save area and the entry vector, and
 * it only ever updates that copy from an RSM IT executed.  So a relocation the
 * SOFTWARE path performed is invisible to the native path.
 *
 * That is not hypothetical: a period BIOS relocates SMBASE early in POST.  With
 * JIT_BUDGET anywhere in 10-20 M the relocating SMI runs on the software path
 * and the later APM SMI runs natively — KVM then vectors to the stale default
 * 0x30000+0x8000, where no handler exists, and the guest triple faults into an
 * endless reboot (measured: every iteration handed off at e000:1a8f and died at
 * `SMI# triggered, APM cmd=0x80`).  Pure-HV runs escape only because KVM does
 * every SMI itself.
 *
 * Mirror on every change instead of at the engine handoff: the handoff has no
 * single choke point, and a value that is always in sync cannot be forgotten by
 * a future path.  MSR_IA32_SMBASE is host-initiated-writable, which is exactly
 * what KVM_SET_MSRS from userspace is. */
#define MSR_IA32_SMBASE  0x9E

/* §smm-switch — the engine switch (vcpu.c) hands the software path KVM's copy (no write-back: it came from there) */
UINT32 smm_smbase(void) { return smbase; }
void   smm_smbase_from_hw(UINT32 v)
{
    if (v != smbase) serial_printf("[SMM] SMBASE %x → %x (KVM's, at the engine switch)\n", smbase, v);
    smbase = v;
}

static void smbase_set(UINT32 v)
{
    smbase = v;
    if (vcpu && vcpu->ops && vcpu->ops->write_msr)
        vcpu->ops->write_msr(vcpu, MSR_IA32_SMBASE, v);
}

/* Cache of the last SMRAMC value written by the guest (i440FX config
 * 0x72).  Used to recompute overlay state at SMI entry / RSM without
 * depending on i440FX module storage.  Default matches i440fx_init
 * reset value (0x02: SMRAM closed, C_BASE_SEG = 010 = 0xA0000). */
static UINT8   cached_smram_reg = 0x02;

/* HPAs saved before SMRAM overlay activation, for precise restoration */
static UINT64  saved_hpa[SMRAM_PAGES];

/* ================================================================== */
/* DRAM access helpers                                                 */
/*                                                                     */
/* SMRAM content lives in main DRAM (guest_mem_base + offset).         */
/* We access it directly, bypassing guest_pages[] which may point to   */
/* VGA VRAM for the 0xA0000-0xBFFFF range.                             */
/* ================================================================== */

static inline UINT32 dram_read32(UINT32 offset)
{
    return *(UINT32 *)(guest_mem_base + offset);
}

static inline void dram_write32(UINT32 offset, UINT32 val)
{
    *(UINT32 *)(guest_mem_base + offset) = val;
    dc_note_write(offset, 4u);                    /* ★상태 저장도 게스트 RAM 쓰기다 — §smc-guard 장부 · §pte-watch */
}

/* ================================================================== */
/* Save / restore guest state to SMRAM save state area                 */
/* ================================================================== */

/* ★§smram-kvm — 세그먼트 AR 은 KVM 의 32-bit SMRAM 꼴로 적는다: 디스크립터 상위 dword 자리 그대로
 *   (type<<8 · S<<12 · DPL<<13 · P<<15 · AVL<<20 · L<<21 · DB<<22 · G<<23 — KVM enter_smm_get_segment_flags /
 *   rsm_set_desc_flags).  vm_seg_t.attrib 는 VMCB 압축 꼴(0–7 = type·S·DPL·P · 8–11 = AVL·L·DB·G)이다.
 *   이 영역은 두 엔진이 «주고받는» 자료다: SeaBIOS 는 재배치 SMI 의 save-state 를 SMRAM 의 backup 에 복사해 두고
 *   다음 call32 SMI 에서 그것을 save-state 자리에 되써 RSM 한다.  재배치를 이 경로(JIT)가, 다음 SMI 를 KVM 이 돌면
 *   (JIT_BUDGET 핸드오프가 POST 안에 떨어진 판) KVM 의 RSM 이 우리 꼴을 읽는다 — 압축 꼴 그대로면 CS 가 P=0·DB=0 으로
 *   읽혀 KVM 이 RSM 에서 EMULATION 오류를 냈다 (2026-11-21 JIT_BUDGET=1000000 Win98 Trio64). */
static inline UINT32 smram_ar_from_attrib(UINT16 a)
{
    return ((UINT32)(a & 0xFFu) << 8) | ((UINT32)(a & 0xF00u) << 12);
}
static inline UINT16 smram_ar_to_attrib(UINT32 f)
{
    /* 이 고침 전에 뜬 스냅샷의 SMRAM (SeaBIOS backup) 엔 압축 꼴이 남아 있다 — 두 꼴은 안 겹친다: KVM 꼴은 하위 8 비트가
     * 늘 0, 압축 꼴은 비트 12 위가 늘 0. */
    if ((f & 0xFFu) && !(f & ~0xFFFu)) return (UINT16)f;
    return (UINT16)(((f >> 8) & 0xFFu) | ((f >> 12) & 0xF00u));
}

static void save_state_to_smram(void)
{
    vcpu_t *v = vcpu;
    UINT32 base = smbase;

    /* §smram-kvm — KVM 처럼 save 영역 (SMBASE+0xFE00..0xFFFF) 을 0 으로 채운 뒤 적는다: 우리가 안 적는 칸 (I/O 재시작 ·
     * auto-HLT 재시작 · int_shadow 0xFF1A) 을 KVM 의 RSM 이 읽는다 — 묵은 값이 남으면 안 된다. */
    for (UINT32 o = 0xFE00u; o < 0x10000u; o += 4u)
        dram_write32(base + o, 0u);

    /* GPRs — via the ops vtable (vcpu_gpr), NOT v->gprs directly: when the
     * SMI fires inside a JIT I/O instruction (sustained jit →
     * OUT 0xB2 → apm_write → here), the live register file is the
     * JIT's jit_cpu_t reached through v->ops (§2.7); v->gprs is
     * the stale last-VMEXIT copy.  SeaBIOS call32_smm hung on exactly this:
     * its just-loaded ECX=CALL32SMM_ENTERID / EBX=resume-EIP were saved
     * stale, so handle_smi never took the trampoline branch and RSM resumed
     * the 16-bit context into a wild `call *di`. */
    dram_write32(base + SMM_OFF_EAX, (UINT32)vcpu_rax(v));
    dram_write32(base + SMM_OFF_ECX, (UINT32)vcpu_gpr(v, VM_GPR_RCX));
    dram_write32(base + SMM_OFF_EDX, (UINT32)vcpu_gpr(v, VM_GPR_RDX));
    dram_write32(base + SMM_OFF_EBX, (UINT32)vcpu_gpr(v, VM_GPR_RBX));
    dram_write32(base + SMM_OFF_ESP, (UINT32)vcpu_rsp(v));
    dram_write32(base + SMM_OFF_EBP, (UINT32)vcpu_gpr(v, VM_GPR_RBP));
    dram_write32(base + SMM_OFF_ESI, (UINT32)vcpu_gpr(v, VM_GPR_RSI));
    dram_write32(base + SMM_OFF_EDI, (UINT32)vcpu_gpr(v, VM_GPR_RDI));

    /* EIP, EFLAGS */
    dram_write32(base + SMM_OFF_EIP,    (UINT32)vcpu_rip(v));
    dram_write32(base + SMM_OFF_EFLAGS, (UINT32)vcpu_rflags(v));

    /* Control registers — only low 32 bits for P6 layout.
     * Save the actual pre-SMI values so RSM can restore them. */
    dram_write32(base + SMM_OFF_CR0, (UINT32)vcpu_cr0(v));
    dram_write32(base + SMM_OFF_CR3, (UINT32)vcpu_cr3(v));
    dram_write32(base + SMM_OFF_CR4, (UINT32)vcpu_cr4(v));

    /* Debug registers */
    dram_write32(base + SMM_OFF_DR6, (UINT32)vcpu_dr6(v));
    dram_write32(base + SMM_OFF_DR7, (UINT32)vcpu_dr7(v));

    /* Segment selectors */
    dram_write32(base + SMM_OFF_ES_SEL, vcpu_seg_sel(v, VM_SEG_ES));
    dram_write32(base + SMM_OFF_CS_SEL, vcpu_seg_sel(v, VM_SEG_CS));
    dram_write32(base + SMM_OFF_SS_SEL, vcpu_seg_sel(v, VM_SEG_SS));
    dram_write32(base + SMM_OFF_DS_SEL, vcpu_seg_sel(v, VM_SEG_DS));
    dram_write32(base + SMM_OFF_FS_SEL, vcpu_seg_sel(v, VM_SEG_FS));
    dram_write32(base + SMM_OFF_GS_SEL, vcpu_seg_sel(v, VM_SEG_GS));

    /* Segment bases */
    dram_write32(base + SMM_OFF_ES_BASE, (UINT32)vcpu_seg(v, VM_SEG_ES).base);
    dram_write32(base + SMM_OFF_CS_BASE, (UINT32)vcpu_seg(v, VM_SEG_CS).base);
    dram_write32(base + SMM_OFF_SS_BASE, (UINT32)vcpu_seg(v, VM_SEG_SS).base);
    dram_write32(base + SMM_OFF_DS_BASE, (UINT32)vcpu_seg(v, VM_SEG_DS).base);
    dram_write32(base + SMM_OFF_FS_BASE, (UINT32)vcpu_seg(v, VM_SEG_FS).base);
    dram_write32(base + SMM_OFF_GS_BASE, (UINT32)vcpu_seg(v, VM_SEG_GS).base);

    /* Segment limits */
    dram_write32(base + SMM_OFF_ES_LIMIT, vcpu_seg(v, VM_SEG_ES).limit);
    dram_write32(base + SMM_OFF_CS_LIMIT, vcpu_seg(v, VM_SEG_CS).limit);
    dram_write32(base + SMM_OFF_SS_LIMIT, vcpu_seg(v, VM_SEG_SS).limit);
    dram_write32(base + SMM_OFF_DS_LIMIT, vcpu_seg(v, VM_SEG_DS).limit);
    dram_write32(base + SMM_OFF_FS_LIMIT, vcpu_seg(v, VM_SEG_FS).limit);
    dram_write32(base + SMM_OFF_GS_LIMIT, vcpu_seg(v, VM_SEG_GS).limit);

    /* Segment access rights */
    dram_write32(base + SMM_OFF_ES_AR, smram_ar_from_attrib(vcpu_seg(v, VM_SEG_ES).attrib));
    dram_write32(base + SMM_OFF_CS_AR, smram_ar_from_attrib(vcpu_seg(v, VM_SEG_CS).attrib));
    dram_write32(base + SMM_OFF_SS_AR, smram_ar_from_attrib(vcpu_seg(v, VM_SEG_SS).attrib));
    dram_write32(base + SMM_OFF_DS_AR, smram_ar_from_attrib(vcpu_seg(v, VM_SEG_DS).attrib));
    dram_write32(base + SMM_OFF_FS_AR, smram_ar_from_attrib(vcpu_seg(v, VM_SEG_FS).attrib));
    dram_write32(base + SMM_OFF_GS_AR, smram_ar_from_attrib(vcpu_seg(v, VM_SEG_GS).attrib));

    /* Descriptor table registers */
    dram_write32(base + SMM_OFF_GDTR_BASE,  (UINT32)vcpu_seg(v, VM_SEG_GDTR).base);
    dram_write32(base + SMM_OFF_GDTR_LIMIT, vcpu_seg(v, VM_SEG_GDTR).limit);
    dram_write32(base + SMM_OFF_IDTR_BASE,  (UINT32)vcpu_seg(v, VM_SEG_IDTR).base);
    dram_write32(base + SMM_OFF_IDTR_LIMIT, vcpu_seg(v, VM_SEG_IDTR).limit);
    dram_write32(base + SMM_OFF_TR_SEL,     vcpu_seg_sel(v, VM_SEG_TR));
    dram_write32(base + SMM_OFF_TR_BASE,    (UINT32)vcpu_seg(v, VM_SEG_TR).base);
    dram_write32(base + SMM_OFF_TR_LIMIT,   vcpu_seg(v, VM_SEG_TR).limit);
    dram_write32(base + SMM_OFF_TR_AR, smram_ar_from_attrib(vcpu_seg(v, VM_SEG_TR).attrib));
    dram_write32(base + SMM_OFF_LDTR_SEL,   vcpu_seg_sel(v, VM_SEG_LDTR));
    dram_write32(base + SMM_OFF_LDTR_BASE,  (UINT32)vcpu_seg(v, VM_SEG_LDTR).base);
    dram_write32(base + SMM_OFF_LDTR_LIMIT, vcpu_seg(v, VM_SEG_LDTR).limit);
    dram_write32(base + SMM_OFF_LDTR_AR, smram_ar_from_attrib(vcpu_seg(v, VM_SEG_LDTR).attrib));

    /* SMBASE and revision */
    dram_write32(base + SMM_OFF_SMBASE,   smbase);
    dram_write32(base + SMM_OFF_REVISION, SMM_REVISION_ID);
}

static void restore_state_from_smram(void)
{
    vcpu_t *v = vcpu;
    UINT32 base = smbase;

    /* GPRs — ops-routed for the same reason as save_state_to_smram (reach
     * the live register file whichever backend is active). */
    vcpu_set_rax(v, dram_read32(base + SMM_OFF_EAX));
    vcpu_set_gpr(v, VM_GPR_RCX, dram_read32(base + SMM_OFF_ECX));
    vcpu_set_gpr(v, VM_GPR_RDX, dram_read32(base + SMM_OFF_EDX));
    vcpu_set_gpr(v, VM_GPR_RBX, dram_read32(base + SMM_OFF_EBX));
    vcpu_set_rsp(v, dram_read32(base + SMM_OFF_ESP));
    vcpu_set_gpr(v, VM_GPR_RBP, dram_read32(base + SMM_OFF_EBP));
    vcpu_set_gpr(v, VM_GPR_RSI, dram_read32(base + SMM_OFF_ESI));
    vcpu_set_gpr(v, VM_GPR_RDI, dram_read32(base + SMM_OFF_EDI));

    /* EIP, EFLAGS */
    vcpu_set_rip(v, dram_read32(base + SMM_OFF_EIP));
    vcpu_set_rflags(v, dram_read32(base + SMM_OFF_EFLAGS));

    /* Control registers — restore pre-SMI values.
     * Backends are responsible for re-applying any vendor-required
     * fixed bits (VMX CR0_FIXED0/FIXED1, SVM cached EFER, etc.). */
    vcpu_set_cr0(v, dram_read32(base + SMM_OFF_CR0));
    vcpu_set_cr3(v, dram_read32(base + SMM_OFF_CR3));
    vcpu_set_cr4(v, dram_read32(base + SMM_OFF_CR4));

    /* Debug registers */
    vcpu_set_dr6(v, dram_read32(base + SMM_OFF_DR6));
    vcpu_set_dr7(v, dram_read32(base + SMM_OFF_DR7));

    /* Segment restore helper */
    #define RESTORE_SEG(which, sel_off, base_off, lim_off, ar_off) do { \
        vm_seg_t seg;                                                    \
        seg.selector = (UINT16)dram_read32(base + (sel_off));            \
        seg.base     = dram_read32(base + (base_off));                   \
        seg.limit    = dram_read32(base + (lim_off));                    \
        seg.attrib   = smram_ar_to_attrib(dram_read32(base + (ar_off))); \
        vcpu_set_seg(v, (which), seg);                                   \
    } while (0)

    RESTORE_SEG(VM_SEG_ES, SMM_OFF_ES_SEL, SMM_OFF_ES_BASE, SMM_OFF_ES_LIMIT, SMM_OFF_ES_AR);
    RESTORE_SEG(VM_SEG_CS, SMM_OFF_CS_SEL, SMM_OFF_CS_BASE, SMM_OFF_CS_LIMIT, SMM_OFF_CS_AR);
    RESTORE_SEG(VM_SEG_SS, SMM_OFF_SS_SEL, SMM_OFF_SS_BASE, SMM_OFF_SS_LIMIT, SMM_OFF_SS_AR);
    RESTORE_SEG(VM_SEG_DS, SMM_OFF_DS_SEL, SMM_OFF_DS_BASE, SMM_OFF_DS_LIMIT, SMM_OFF_DS_AR);
    RESTORE_SEG(VM_SEG_FS, SMM_OFF_FS_SEL, SMM_OFF_FS_BASE, SMM_OFF_FS_LIMIT, SMM_OFF_FS_AR);
    RESTORE_SEG(VM_SEG_GS, SMM_OFF_GS_SEL, SMM_OFF_GS_BASE, SMM_OFF_GS_LIMIT, SMM_OFF_GS_AR);

    /* Descriptor table registers */
    {
        vm_seg_t gdtr = vcpu_seg(v, VM_SEG_GDTR);
        gdtr.base  = dram_read32(base + SMM_OFF_GDTR_BASE);
        gdtr.limit = dram_read32(base + SMM_OFF_GDTR_LIMIT);
        vcpu_set_seg(v, VM_SEG_GDTR, gdtr);

        vm_seg_t idtr = vcpu_seg(v, VM_SEG_IDTR);
        idtr.base  = dram_read32(base + SMM_OFF_IDTR_BASE);
        idtr.limit = dram_read32(base + SMM_OFF_IDTR_LIMIT);
        vcpu_set_seg(v, VM_SEG_IDTR, idtr);
    }

    RESTORE_SEG(VM_SEG_TR,   SMM_OFF_TR_SEL,   SMM_OFF_TR_BASE,   SMM_OFF_TR_LIMIT,   SMM_OFF_TR_AR);
    RESTORE_SEG(VM_SEG_LDTR, SMM_OFF_LDTR_SEL, SMM_OFF_LDTR_BASE, SMM_OFF_LDTR_LIMIT, SMM_OFF_LDTR_AR);

    #undef RESTORE_SEG

    /* §smm-cpl — CPL comes back with the state it belongs to: V86 = 3 · protected mode = SS.DPL · real mode = 0.  (KVM derives
     * it from SS itself; the JIT tracks it apart, so the software path has to say it — an RSM back into a DOS box under
     * JemmEx otherwise ran it at the SMM handler's CPL 0.) */
    {
        const UINT64 fl = vcpu_rflags(v), cr0 = vcpu_cr0(v);
        UINT8 cpl = (fl & (1ULL << 17)) ? 3u : (cr0 & 1u) ? (UINT8)((vcpu_seg(v, VM_SEG_SS).attrib >> 5) & 3u) : 0u;
        vcpu_set_cpl(v, cpl);
    }

    /* SMBASE relocation: guest may have written a new SMBASE */
    smbase_set(dram_read32(base + SMM_OFF_SMBASE));
}

/* ================================================================== */
/* SMRAM overlay management                                            */
/* ================================================================== */

/* Save current HPAs for 0xA0000-0xBFFFF from guest_pages[], then
 * remap to main DRAM (SMRAM content). */
static void activate_overlay(void)
{
    if (overlay_active) return;

    for (UINTN i = 0; i < SMRAM_PAGES; i++) {
        UINT64 gpa = SMRAM_BASE + i * GUEST_PAGE_SIZE;
        /* Save current HPA (identity mapping: HVA == HPA) */
        saved_hpa[i] = (UINT64)guest_pages[gpa >> GUEST_PAGE_SHIFT];
        /* Remap to DRAM */
        UINT64 dram_hpa = (UINT64)guest_mem_base + gpa;
        vm_remap_page(vcpu, gpa, dram_hpa, TRUE, TRUE, TRUE);
    }

    overlay_active = TRUE;
}

/* Restore HPAs saved before overlay activation. */
static void deactivate_overlay(void)
{
    if (!overlay_active) return;

    for (UINTN i = 0; i < SMRAM_PAGES; i++) {
        UINT64 gpa = SMRAM_BASE + i * GUEST_PAGE_SIZE;
        vm_remap_page(vcpu, gpa, saved_hpa[i], TRUE, TRUE, TRUE);
    }

    overlay_active = FALSE;

    /* The HPA restoration above hard-codes RW+exec; if VGA was in
     * trap mode before SMM entry it now has the wrong permissions
     * (its EPT path was suppressed by the overlay-active guard
     * during SMM and never tracked our intended trap state).
     * Re-apply now so any planar-write trap is back in force. */
    vga_mem_ept_update();
    /* ★…and the B window.  vga_mem_ept_update covers 0xA0000-0xAFFFF; S3 / Cirrus re-claim
     * 0xB0000-0xBFFFF from their own hooks, but the cards on the plain VGA path (Standard
     * VGA · Voodoo3) are claimed only by vga_update_legacy_window — and the RWX restore
     * above had just handed those pages back direct.  Measured on the real Award board
     * (p65up5): FDAPM's APM calls go through SMI, after the first one every text write
     * landed flat in VRAM behind the trap and the screen froze on the last frame drawn
     * before it (B8000 read back the new text). */
    vga_update_legacy_window();
}

/* ================================================================== */
/* Public API                                                          */
/* ================================================================== */

void smm_init(void)
{
    in_smm = FALSE;
    overlay_active = FALSE;
    smbase_set(SMM_DEFAULT_SMBASE);

    /* No stub handler.  SeaBIOS installs its own relocator at
     * BUILD_SMM_INIT_ADDR + 0x8000 (= 0x38000) before issuing the
     * first SMI.  A pre-seeded HLT here would VMEXIT immediately and
     * leave SeaBIOS busy-waiting on PORT_SMI_STATUS forever. */

    extern snapshot_device_ops_t smm_snap_ops;
    snapshot_register(&smm_snap_ops);

    /* §owned-ranges (tools/snapshot.h) — this module carries SMRAM's contents,
     * but the memory section carries the VGA aperture for the same GPAs (it is
     * the guest's view, and outside SMM that IS what the guest sees there).  A
     * receiver that keeps guest RAM and SMRAM in ONE array — 86Box does; its
     * SMRAM backing is literally ram[0xA0000..] — would apply those VGA bytes
     * over the handler this module just restored, and the first SMI after the
     * resume would execute them.  Declaring the range tells it not to. */
    {
        void snapshot_register_owned_module(void);
        snapshot_register_owned_module();
        snapshot_declare_owned_range(SMRAM_BASE, SMRAM_SIZE, "smm");
    }

    serial_print("[SMM] Initialized (SMBASE=0x");
    serial_print_hex(smbase);
    serial_print(")\n");
}

int smi_log_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("SMI_LOG"); on = e && *e && *e != '0'; }
    return on;
}

/* §snap-at-event — pin a repro anchor to an EVENT, not to a wall-clock second.
 *
 * Two-axis rounds are slow because both axes re-traverse the same long prefix
 * every time.  The fix is to re-anchor: capture a snapshot deep in the run and
 * start future rounds there (the oracle can graft it since 86box/osa_snap_smm).
 *
 * ★The anchor must be an ADDRESS, not a request.
 *
 * The first shape of this hook called snapshot_request_debug() at the Nth SMI
 * and let §deferred-snap take it "at the next instruction boundary".  Measured
 * 2026-08-18 on this exact path: the request went in at the first SMI and the
 * file was not written until SEVEN more SMIs had come and gone — the taker sits
 * at the jit WINDOW tail, and this build runs sustained JIT, so that
 * boundary is rare.  The anchor it produced sat AFTER the whole SMM phase it was
 * meant to precede, which is invisible in the resulting asset: the resumed run
 * simply has no SMM activity, and nothing says why.
 *
 * So this function no longer captures on its own.  It MEASURES the coordinate
 * (guest CS:EIP of the SMI-causing instruction) and LOGS it every SMI — a pure
 * read, safe from inside the handler — then fires TRAP_SMI so TRAP=smi[:N]/<act>
 * decides any action.  For a snapshot anchored BEFORE the SMM phase, take the
 * coordinate off a run and re-arm at that linear address (run.c §snap-at-lin) or
 * TRAP=eip:cs:ip; a snapshot REQUEST here lands too late (sustained JIT, the
 * taker sits at a rare window tail — measured 2026-08-18).
 *
 * §1.1: detect always, log with SMI_LOG=1; extra action only via TRAP (was SNAP_AT_SMI).  Counted
 * BEFORE the native-SMM early return below so every engine counts the same. */
static void smm_snap_at_event(void)
{
    /* §1.1 — 감지는 항상, 한 줄 로그는 SMI_LOG=1 일 때 (§smi-log), 행동은 TRAP=smi[:N] 이 정한다(옛 SNAP_AT_SMI 삭제).
     * N 번째 SMI 에서 con/snap/ring/… 를 하려면 TRAP=smi:N/ring 처럼. */
    static UINT64 n_smi;
    n_smi++;

    vcpu_t  *v   = vcpu;
    UINT16   cs  = vcpu_seg_sel(v, VM_SEG_CS);
    UINT64   eip = vcpu_rip(v);
    UINT64   lin = vcpu_seg(v, VM_SEG_CS).base + eip;

    /* eax · ecx · edx — SeaBIOS call32_smm carries its request there (ecx = 1234h enter / 5678h return · edx = the 32-bit function) */
    if (smi_log_on()) serial_printf("[smi] #%lu — guest at %x:%lx (lin %lx) eax %x ecx %x edx %x\n",
                  n_smi, (UINT32)cs, eip, lin, (UINT32)vcpu_gpr(v, 0), (UINT32)vcpu_gpr(v, 1), (UINT32)vcpu_gpr(v, 2));
    trap_hit(TRAP_SMI, (UINT32)n_smi, 0);
}

void smm_enter(void)
{
    smm_snap_at_event();

    /* Native-SMM backend (KVM): assert SMI# at the CPU and let the kernel save
     * state, run the handler, and RSM in-kernel.  Valid ONLY when the hardware
     * VM is the executor — when the JIT is running (sustained jit
     * dispatched this APM OUT) KVM_SMI would fire into the idle KVM vCPU, which
     * never runs, so the handler would never execute.  In that case fall through
     * to the software SMM path below: it drives entry/exit on the JIT's
     * live state (vcpu->ops == jit_ops), and ih_rsm handles the closing rsm
     * (KVM surfaces no RSM exit; the software path uses smm_rsm directly). */
    if (!jit_is_executing() && vcpu->ops->raise_smi && vcpu->ops->raise_smi(vcpu))
        return;

    if (in_smm) {
        /* Nested SMI — not supported (matches i440FX behavior) */
        serial_print("[SMM] Nested SMI ignored\n");
        return;
    }

    if (smi_log_on()) serial_print("[SMM] SMI# — entering SMM\n");

    /* 1. Save guest state to SMRAM save state area (in DRAM) */
    save_state_to_smram();

    /* 2. Enter SMM.  Recompute overlay state — with in_smm=TRUE the
     * policy engine activates the 0xA0000-0xBFFFF window onto DRAM
     * regardless of the SMRAMC D_OPEN bit, so the handler can fetch
     * from SMBASE+0x8000 (= 0xa8000 once relocated). */
    in_smm = TRUE;
    smm_update_overlay(cached_smram_reg);

    /* 4. Set CS:IP to SMM entry point */
    vcpu_set_rip(vcpu, SMM_ENTRY_OFFSET);
    vm_seg_t cs = vcpu_seg(vcpu, VM_SEG_CS);
    cs.selector = (UINT16)(smbase >> 4);
    cs.base     = smbase;
    cs.limit    = 0xFFFFFFFF;
    cs.attrib   = 0x009B;  /* present, readable, code, accessed */
    vcpu_set_seg(vcpu, VM_SEG_CS, cs);

    /* 5. Set data segments to flat real mode */
    vm_seg_t ds = {0};
    ds.selector = 0x0000;
    ds.base     = 0x00000000;
    ds.limit    = 0xFFFFFFFF;
    ds.attrib   = 0x0093;  /* present, writable, data, accessed */
    vcpu_set_seg(vcpu, VM_SEG_DS, ds);
    vcpu_set_seg(vcpu, VM_SEG_ES, ds);
    vcpu_set_seg(vcpu, VM_SEG_FS, ds);
    vcpu_set_seg(vcpu, VM_SEG_GS, ds);
    vcpu_set_seg(vcpu, VM_SEG_SS, ds);

    /* 6. Drop CR0.{PE,PG,EM,TS} and clear CR4 per Intel SDM 34.5
     * (SMM entry forces real-mode, no paging, no protection extensions).
     * The original CR0/CR4 are already saved in SMRAM and will be
     * restored by RSM.  Without this, SeaBIOS's SMI_INSN
     * (`ljmpw $SEG_BIOS, $...`) is interpreted as a protected-mode
     * far jump and faults. */
    {
        UINT64 cr0 = vcpu_cr0(vcpu);
        cr0 &= ~((1ULL << 0)   /* PE */
               | (1ULL << 31)  /* PG */
               | (1ULL << 2)   /* EM */
               | (1ULL << 3)); /* TS */
        vcpu_set_cr0(vcpu, cr0);
        vcpu_set_cr4(vcpu, 0);
    }

    /* 7. EFLAGS = 00000002h (SDM 34.5.1 «Processor Register Initialization in SMM») — IF, and also VM: an SMI taken in V86
     *    mode enters SMM in real mode, not in V86.  Clearing only IF left VM set on the software path, so the handler ran as
     *    «V86 with PE=0» (SeaBIOS call32_smm from a DOS box under JemmEx — the 32-bit virtio-blk driver it calls · §smm-eflags).
     *    The saved EFLAGS (VM included) comes back at RSM from the save area. */
    vcpu_set_rflags(vcpu, 0x2ULL);
    /* §smm-cpl — and CPL 0.  KVM takes CPL from SS; the JIT keeps its own and it still said 3 after an SMI from V86 — the
     *    handler's `ljmpl` to 32-bit code then ran as «PM · CPL 3» and faulted into a triple fault (SeaBIOS call32_smm for
     *    virtio-blk from FreeDOS under JemmEx — the first SMI after JemmEx turned paging/V86 on). */
    vcpu_set_cpl(vcpu, 0);
}

BOOLEAN smm_rsm(void)
{
    if (!in_smm)
        return FALSE;

    if (smi_log_on()) serial_print("[SMM] RSM — leaving SMM\n");

    /* 1. Restore guest state from SMRAM (reads from DRAM) */
    restore_state_from_smram();

    /* 2. Exit SMM and re-evaluate overlay against the current SMRAMC.
     * If the guest left D_OPEN=1 (e.g., SeaBIOS between stub install
     * and SMRAM close), the overlay must stay active so subsequent
     * non-SMM writes to 0xA0000-0xBFFFF land in SMRAM DRAM rather
     * than VGA VRAM.  Unconditional deactivate here previously caused
     * SeaBIOS's `smm->codeentry = SMI_INSN` write (right after RSM)
     * to miss DRAM, leaving the relocated handler slot empty.  Once
     * SeaBIOS sets D_OPEN=0 the next SMRAMC write path will bring the
     * overlay down correctly. */
    in_smm = FALSE;
    smm_update_overlay(cached_smram_reg);
    {   extern void vcpu_cpu_req_rearm(void); vcpu_cpu_req_rearm(); }   /* §smm-rearm — SMM 이라 미룬 엔진 요청 (vcpu.c) */

    /* 3. Restore VGA EPT permissions (planar modes need write trapping) — both windows. */
    vga_mem_ept_update();
    if (!smm_overlay_active()) vga_update_legacy_window();

    return TRUE;
}

BOOLEAN smm_is_active(void)
{
    return in_smm;
}

BOOLEAN smm_overlay_active(void)
{
    return overlay_active;
}

void smm_update_overlay(UINT8 smram_reg)
{
    cached_smram_reg = smram_reg;

    BOOLEAN should_be_active = FALSE;

    if (smram_reg & SMRAM_G_SMRAME) {
        if (smram_reg & SMRAM_D_OPEN) {
            /* SMRAM visible outside SMM */
            should_be_active = TRUE;
        } else if (in_smm) {
            /* D_CLS or default: SMRAM only visible during SMM */
            should_be_active = TRUE;
        }
    }

    if (should_be_active && !overlay_active)
        activate_overlay();
    else if (!should_be_active && overlay_active)
        deactivate_overlay();
}

/* ================================================================== */
/* Snapshot support                                                    */
/*                                                                     */
/* SMRAM contents (at guest_mem_base + 0xA0000) ride along with the    */
/* engine's raw RAM dump.  This module owns only the policy state:     */
/* in_smm / overlay_active / smbase / cached_smram_reg, plus the       */
/* saved_hpa[] cache of pre-overlay mappings.                          */
/*                                                                     */
/* saved_hpa[] are HVAs of VGA VRAM pages, captured by activate_overlay  */
/* and consumed by deactivate_overlay.  HVAs depend on the saving       */
/* session's PMM allocation (differs across cross-boot reload)     */
/* so the cached values are stale after cross-boot.                    */
/*                                                                     */
/* Strategy: save only zero bytes for saved_hpa when overlay_active is */
/* FALSE — the cache is unused in that state, so zeroing breaks no     */
/* invariant and keeps cross-boot snapshots safe.  When overlay_active */
/* is TRUE (very short SMI window) we save the values verbatim — the   */
/* same-session S3 path can reload safely; cross-boot reload during   */
/* that window remains a known limitation, logged on load.             */
/*                                                                     */
/* 설계 = docs/platform/DESIGN-SNAPSHOT-CORRECTNESS.md (host pointer 저장 금지). */
/* ================================================================== */

typedef struct __attribute__((packed)) {
    UINT8  in_smm;
    UINT8  overlay_active;
    UINT8  cached_smram_reg;
    UINT8  reserved;
    UINT32 smbase;
    UINT64 saved_hpa[SMRAM_PAGES];
} smm_snap_v1_t;

/* ★v2 — the payload now carries SMRAM's CONTENTS, not just its registers.
 *
 * 0xA0000-0xBFFFF is an ALIAS: outside SMM the EPT points it at the video
 * card's VRAM, inside SMM the overlay points it at main DRAM, and the BIOS's
 * SMM handler lives in that DRAM at SMBASE+0x8000.  The guest-memory image
 * cannot carry both — `guest_page_src()` follows the CURRENT EPT mapping on
 * purpose (snapshot.c §mem-image-is-the-guest-view: the image must be what the
 * guest sees at each GPA, because a foreign axis applies it over its linear
 * ram[]).  Outside SMM that means the image carries the VGA bytes there, and
 * the SMM handler was never written to the file at all.
 *
 * ★The hole is invisible to a round-trip gate: saver and loader agree that
 * A0000-BFFFF is 'VGAR', so re-saving reproduces the same file byte for byte.
 * What it is NOT invisible to is the guest — the first SMI after a resume
 * enters at SMBASE+0x8000, reads 0xFF from an aperture nobody backed, and dies.
 *
 * Measured 2026-08-18, win95-fb-prevxd-trio64 (Win95 first boot, resumed):
 *     [PIIX3] SMI# triggered, APM cmd=0x58
 *     [SMM]   SMI# — entering SMM
 *     [jit-gap]   invalid mode=real cpl=0 op=ff ff 00 @ a000:ff70
 *     [jit-yield] eventinj kind=3 vec=6 (#UD) @ a000:ff70   ← 반복
 * with the payload's own smbase decoding to 0x000A0000 (restore was fine) and
 * `snap_inspect mem <file> 0xA8000` answering "kind 'VGAR'" — the handler was
 * simply not in the file.  ★A cold boot of the same disk takes 8 SMIs with
 * zero #UD, which is what says this is the exchange format and not our SMM.
 *
 * Streaming rather than a fixed payload because 128 KB does not fit the ~4 KB
 * workbuf, and RLE because SMRAM is mostly zeros outside the handler. */
static EFI_STATUS smm_snap_apply(const smm_snap_v1_t *s);

static UINT32 smm_snap_size_fn(void)
{
    return (UINT32)(sizeof(smm_snap_v1_t) + SMRAM_SIZE);
}

static UINT64 smm_snap_estimate_fn(void)
{
    return sizeof(smm_snap_v1_t)
         + snapshot_estimate_pages_rle((const UINT8 *)guest_mem_base + SMRAM_BASE,
                                       SMRAM_SIZE);
}

static void smm_snap_fill(smm_snap_v1_t *s)
{
    s->in_smm           = in_smm ? 1 : 0;
    s->overlay_active   = overlay_active ? 1 : 0;
    s->cached_smram_reg = cached_smram_reg;
    s->reserved         = 0;
    s->smbase           = smbase;
    /* saved_hpa[] only matters while overlay_active.  Zero the cache
     * when not in use so cross-boot snapshots carry no stale HVAs. */
    for (UINTN i = 0; i < SMRAM_PAGES; i++)
        s->saved_hpa[i] = overlay_active ? saved_hpa[i] : 0;
}

static EFI_STATUS smm_snap_save_stream(meta_file_t *f)
{
    smm_snap_v1_t s;
    smm_snap_fill(&s);
    EFI_STATUS st = meta_write(f, &s, sizeof(s));
    if (EFI_ERROR(st)) return st;

    /* ★Read the DRAM directly, never the GPA.  Outside SMM the GPA is the
     * card's VRAM — going through it would save the VGA bytes a second time
     * and still leave the handler behind. */
    return snapshot_save_pages_rle(f,
                                   (const UINT8 *)guest_mem_base + SMRAM_BASE,
                                   SMRAM_SIZE);
}

static EFI_STATUS smm_snap_load_stream(meta_file_t *f, UINT32 size)
{
    (void)size;   /* RLE 후 크기는 가변 — TLV.size 만 신뢰한다 (i440fx 와 동일) */
    smm_snap_v1_t s;
    UINTN got = 0;
    EFI_STATUS st = meta_read(f, &s, sizeof(s), &got);
    if (EFI_ERROR(st)) return st;
    if (got != sizeof(s)) return EFI_END_OF_FILE;

    st = smm_snap_apply(&s);
    if (EFI_ERROR(st)) return st;

    return snapshot_load_pages_rle(f, (UINT8 *)guest_mem_base + SMRAM_BASE,
                                   SMRAM_SIZE);
}

static EFI_STATUS smm_snap_apply(const smm_snap_v1_t *s)
{
    in_smm           = s->in_smm ? TRUE : FALSE;
    overlay_active   = s->overlay_active ? TRUE : FALSE;
    cached_smram_reg = s->cached_smram_reg;
    smbase_set(s->smbase);
    for (UINTN i = 0; i < SMRAM_PAGES; i++)
        saved_hpa[i] = s->saved_hpa[i];
    if (overlay_active) {
        /* Cross-boot reload during an SMI overlay window: saved_hpa
         * may point to a dead VGA allocation.  Logged but not blocked
         * — the same-session S3 path is the common case and works. */
        serial_print("[SMM] WARN: snapshot loaded with overlay_active=TRUE; "
                     "saved_hpa may be stale on cross-boot reload\n");
    }
    return EFI_SUCCESS;
}

snapshot_device_ops_t smm_snap_ops = {
    .name        = "smm",
    .magic       = 0x204D4D53U,    /* 'SMM ' */
    /* ★2 — payload now carries SMRAM contents; v1 files are rejected on
     * purpose.  A v1 file resumes into an SMI that finds no handler, which is
     * a silent death several minutes later; refusing it says so immediately. */
    .version     = 2,
    .size        = smm_snap_size_fn,
    .estimate    = smm_snap_estimate_fn,
    .fingerprint = NULL,
    .save_stream = smm_snap_save_stream,
    .load_stream = smm_snap_load_stream,
};
