/*
 * host/vcpu_soft.c — the vCPU with no hypervisor under it (§soft · DESIGN-WINDOWS-PORT.md §박스 러너 0a).
 *
 * The JIT owns the running register file (jit_cpu_t) and swaps its own vm_ops in for every window
 * (run.c jit_ops_init).  What it still asks of the «hardware» backend underneath is storage: the
 * state at handoffs, CR2 · DR6/DR7 · EFER, the MSRs the hardware models (APIC base · MTRRs · PAT ·
 * SYSENTER …), the FPU image the JIT runs on, and the snapshot baseline (HWST blob).  On a host
 * without KVM (Windows without WHPX · Linux without /dev/kvm · OSA_NO_HV=1) this file is that
 * backend: plain memory, no VM.
 *
 * What it cannot do is run a guest instruction — `vmrun` never happens.  The JIT_ONLY driver takes a
 * one-instruction VM step only for a coverage gap (vcpu.c); with this backend that is a named stop
 * (`[soft]` line), not a silent fallback.  Measured 2026-11-25 on the KVM axis: Win98 boot 100 s ·
 * Doom2 · Quake timedemos = zero gaps.
 *
 * Encodings are the KVM backend's (seg attrib = VMCB-compressed · HWST blob), so snapshots move
 * between the two backends.  Reset values = what KVM's reset + kvm_backend_create_vcpu leave.
 */
#include "vm.h"
#include "tools/serial.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

BOOLEAN g_vm_soft;                       /* TRUE = this run has no hypervisor (vm_soft_init) */
BOOLEAN g_vm_hv_known;                  /* TRUE = vmm_main tried the hypervisor (g_vm_soft is the answer) */

/* Will a machine started here run on a hypervisor?  (auto) Execution Engine shows the engine that will really run
 * (setup_cfg_engine · 사용자 12-06): in a run, the answer vmm_main got · in the Manager / Setup with no VM (§setup-novm), a
 * probe — KVM: /dev/kvm openable · Windows: the Windows Hypervisor Platform present and OSA_WHPX≠0. */
BOOLEAN host_hv_present(void)
{
    if (g_vm_hv_known) return !g_vm_soft;
    const char *nh = getenv("OSA_NO_HV");
    if (nh && nh[0] == '1') return FALSE;
#ifdef _WIN32
    extern BOOLEAN whpx_hv_present(void);
    return whpx_hv_present();
#else
    return access("/dev/kvm", R_OK | W_OK) == 0;
#endif
}

typedef struct {
    UINT64  rax, rsp, rip, rflags;
    UINT64  gpr[6];                      /* VM_GPR_* order */
    UINT64  cr0, cr2, cr3, cr4, efer;
    UINT64  dr6, dr7;
    vm_seg_t seg[10];                    /* VM_SEG_ES … VM_SEG_TR */
    UINT8   cpl;
    BOOLEAN int_shadow;
    vm_event_t pend_event;
    vm_vintr_t pend_vintr;
    UINT8 __attribute__((aligned(16))) fxsave[512];
} soft_vcpu_t;

static inline soft_vcpu_t *SV(vcpu_t *v) { return (soft_vcpu_t *)v->backend; }

/* ── MSRs the hardware backend models (KVM's values at reset · §msr-handoff list in cpux_snap.c).
 *    msr_emu owns its own indices (TSC · microcode · the P6 L2 block) — the JIT asks it first.
 *    Anything else is not a register on this CPU: read/write refuses → the guest's #GP. */
typedef struct { UINT32 idx; UINT64 val; } soft_msr_t;
static soft_msr_t g_msr[] = {
    { 0x0000001B, 0xFEE00100ull },        /* APIC_BASE — BSP, global enable clear (kvm_backend_set_cpuid does the same) */
    { 0x00000020, 0 }, { 0x0000002A, 0 }, { 0x00000033, 0 },
    { 0x00000088, 0 }, { 0x00000089, 0 }, { 0x0000008A, 0 },
    { 0x000000C1, 0 }, { 0x000000C2, 0 },
    { 0x000000FE, 0x508ull },             /* MTRRcap — 8 variable · fixed · WC (KVM) */
    { 0x00000116, 0 }, { 0x00000118, 0 }, { 0x00000119, 0 }, { 0x0000011A, 0 }, { 0x0000011B, 0 }, { 0x0000011E, 0 },
    { 0x00000174, 0 }, { 0x00000175, 0 }, { 0x00000176, 0 },   /* SYSENTER CS/ESP/EIP */
    { 0x0000017B, 0 },                    /* MCG_CTL */
    { 0x00000186, 0 }, { 0x00000187, 0 },
    { 0x000001D9, 0 },                    /* DEBUGCTL */
    { 0x000001E0, 0 },
    { 0x00000200, 0 }, { 0x00000201, 0 }, { 0x00000202, 0 }, { 0x00000203, 0 },
    { 0x00000204, 0 }, { 0x00000205, 0 }, { 0x00000206, 0 }, { 0x00000207, 0 },
    { 0x00000208, 0 }, { 0x00000209, 0 }, { 0x0000020A, 0 }, { 0x0000020B, 0 },
    { 0x0000020C, 0 }, { 0x0000020D, 0 }, { 0x0000020E, 0 }, { 0x0000020F, 0 },
    { 0x00000250, 0 }, { 0x00000258, 0 }, { 0x00000259, 0 },
    { 0x00000268, 0 }, { 0x00000269, 0 }, { 0x0000026A, 0 }, { 0x0000026B, 0 },
    { 0x0000026C, 0 }, { 0x0000026D, 0 }, { 0x0000026E, 0 }, { 0x0000026F, 0 },
    { 0x00000277, 0x0007040600070406ull },   /* PAT */
    { 0x000002FF, 0 },                    /* MTRRdefType */
    { 0xC0000080, 0 },                    /* EFER (also HWST_EFER) */
};
#define SOFT_NMSR (sizeof g_msr / sizeof g_msr[0])

static soft_msr_t *msr_slot(UINT32 idx)
{
    for (UINT32 i = 0; i < SOFT_NMSR; i++) if (g_msr[i].idx == idx) return &g_msr[i];
    return NULL;
}
/* §soft-mce (12-07) — the machine-check MSRs as KVM keeps them in-kernel (no KVM_X86_SETUP_MCE: mcg_cap = 32 banks ·
 * set_msr_mce): MCG_CAP = 32 (read-only) · MCG_STATUS · MCi_CTL/STATUS/ADDR/MISC (400h + 4i) read 0 until written ·
 * CTL takes only 0 or all-ones (bit 10 aside) · a STATUS write only 0.  Missing, XP's halmacpi got #GP on MCG_CAP / MC0_CTL
 * = STOP 0x7E at boot and rebooted (OSA_NO_HV=1 · i845 — the Windows box runner without WHPX; §whpx-mce is WHPX's). */
static UINT64 g_mcg_status, g_mce[4 * 32];
static BOOLEAN soft_mce(UINT32 idx, BOOLEAN wr, UINT64 *val, BOOLEAN *ok)
{
    *ok = TRUE;
    if (idx == 0x179u) { if (wr) *ok = FALSE; else *val = 32; return TRUE; }
    if (idx == 0x17Au) { if (wr) g_mcg_status = *val; else *val = g_mcg_status; return TRUE; }
    if (idx >= 0x400u && idx < 0x400u + 4u * 32u) {
        UINT32 o = idx - 0x400u;
        if (!wr) { *val = g_mce[o]; return TRUE; }
        if ((o & 3u) == 0 && *val != 0 && (*val | (1ull << 10) | 1) != ~0ull) { *ok = FALSE; return TRUE; }
        if ((o & 3u) == 1 && *val != 0) { *ok = FALSE; return TRUE; }
        g_mce[o] = *val;
        return TRUE;
    }
    return FALSE;
}
static BOOLEAN s_read_msr(vcpu_t *v, UINT32 idx, UINT64 *val)
{
    BOOLEAN ok;
    if (soft_mce(idx, FALSE, val, &ok)) return ok;
    if (idx == 0xC0000080u) { *val = SV(v)->efer; return TRUE; }
    soft_msr_t *m = msr_slot(idx);
    if (!m) return FALSE;
    *val = m->val;
    return TRUE;
}
static BOOLEAN s_write_msr(vcpu_t *v, UINT32 idx, UINT64 val)
{
    BOOLEAN ok;
    if (soft_mce(idx, TRUE, &val, &ok)) return ok;
    if (idx == 0xC0000080u) { SV(v)->efer = val; return TRUE; }
    if (idx == 0x000000FEu) return FALSE;            /* MTRRcap is read-only (#GP) */
    soft_msr_t *m = msr_slot(idx);
    if (!m) return FALSE;
    m->val = val;
    return TRUE;
}
static UINT32 s_msrs_get(vcpu_t *v, const UINT32 *idx, UINT64 *val, UINT32 n)
{ UINT32 i = 0; for (; i < n; i++) if (!s_read_msr(v, idx[i], &val[i])) break; return i; }
static UINT32 s_msrs_set(vcpu_t *v, const UINT32 *idx, const UINT64 *val, UINT32 n)
{ UINT32 i = 0; for (; i < n; i++) if (!s_write_msr(v, idx[i], val[i])) break; return i; }

/* ── registers ── */
static UINT64 s_get_rax(vcpu_t *v)            { return SV(v)->rax; }
static void   s_set_rax(vcpu_t *v, UINT64 x)  { SV(v)->rax = x; }
static UINT64 s_get_rsp(vcpu_t *v)            { return SV(v)->rsp; }
static void   s_set_rsp(vcpu_t *v, UINT64 x)  { SV(v)->rsp = x; }
static UINT64 s_get_rip(vcpu_t *v)            { return SV(v)->rip; }
static void   s_set_rip(vcpu_t *v, UINT64 x)  { SV(v)->rip = x; }
static UINT64 s_get_rflags(vcpu_t *v)         { return SV(v)->rflags; }
static void   s_set_rflags(vcpu_t *v, UINT64 x) { SV(v)->rflags = x; }
static UINT64 s_get_gpr(vcpu_t *v, int i)     { return (i >= 0 && i < 6) ? SV(v)->gpr[i] : 0; }
static void   s_set_gpr(vcpu_t *v, int i, UINT64 x) { if (i >= 0 && i < 6) SV(v)->gpr[i] = x; }
static UINT64 s_get_cr0(vcpu_t *v)            { return SV(v)->cr0; }
static void   s_set_cr0(vcpu_t *v, UINT64 x)  { SV(v)->cr0 = x; }
static UINT64 s_get_cr2(vcpu_t *v)            { return SV(v)->cr2; }
static void   s_set_cr2(vcpu_t *v, UINT64 x)  { SV(v)->cr2 = x; }
static UINT64 s_get_cr3(vcpu_t *v)            { return SV(v)->cr3; }
static void   s_set_cr3(vcpu_t *v, UINT64 x)  { SV(v)->cr3 = x; }
static UINT64 s_get_cr4(vcpu_t *v)            { return SV(v)->cr4; }
static void   s_set_cr4(vcpu_t *v, UINT64 x)  { SV(v)->cr4 = x; }
static UINT64 s_get_fault_addr(vcpu_t *v)     { return SV(v)->cr2; }
static UINT64 s_get_dr6(vcpu_t *v)            { return SV(v)->dr6; }
static void   s_set_dr6(vcpu_t *v, UINT64 x)  { SV(v)->dr6 = x; }
static UINT64 s_get_dr7(vcpu_t *v)            { return SV(v)->dr7; }
static void   s_set_dr7(vcpu_t *v, UINT64 x)  { SV(v)->dr7 = x; }
static void   s_sync_dr(vcpu_t *v)            { (void)v; }     /* DR0-3 live in vcpu_t.dr[] only */
static vm_seg_t s_get_seg(vcpu_t *v, int w)   { return (w >= 0 && w < 10) ? SV(v)->seg[w] : (vm_seg_t){0}; }
static void   s_set_seg(vcpu_t *v, int w, vm_seg_t s)
{
    if (w < 0 || w >= 10) return;
    if (w == VM_SEG_GDTR || w == VM_SEG_IDTR) { s.selector = 0; s.attrib = 0; s.limit &= 0xFFFFu; }   /* KVM's dtable */
    SV(v)->seg[w] = s;
}
static UINT8  s_get_cpl(vcpu_t *v)            { return SV(v)->cpl; }
static void   s_set_cpl(vcpu_t *v, UINT8 c)   { SV(v)->cpl = c & 3u; }
static BOOLEAN s_get_int_shadow(vcpu_t *v)    { return SV(v)->int_shadow; }
static void   s_set_int_shadow(vcpu_t *v, BOOLEAN on) { SV(v)->int_shadow = on; }

/* ── events: the JIT delivers its own; these are only the snapshot's storage ── */
static void s_inject_event(vcpu_t *v, UINT8 vec, UINT8 type, UINT32 err, BOOLEAN has_err)
{
    soft_vcpu_t *s = SV(v);
    s->pend_event.valid = TRUE; s->pend_event.vector = vec; s->pend_event.kind = type;
    s->pend_event.error_code_valid = has_err; s->pend_event.error_code = err;
}
static void s_get_event(vcpu_t *v, vm_event_t *o)            { *o = SV(v)->pend_event; }
static void s_set_event(vcpu_t *v, const vm_event_t *e)      { SV(v)->pend_event = *e; }
static void s_get_pending_vintr(vcpu_t *v, vm_vintr_t *o)    { *o = SV(v)->pend_vintr; }
static void s_set_pending_vintr(vcpu_t *v, const vm_vintr_t *vi) { SV(v)->pend_vintr = *vi; }
static void s_clear_intr_state(vcpu_t *v)                    { SV(v)->int_shadow = FALSE; }
static BOOLEAN s_raise_smi(vcpu_t *v)                        { (void)v; return FALSE; }   /* → software SMM (smm.c) */
static void s_request_irq_window(vcpu_t *v)                  { (void)v; }
static void s_clear_irq_window(vcpu_t *v)                    { (void)v; }
static BOOLEAN s_irq_injectable(vcpu_t *v)                   { (void)v; return FALSE; }
static int  s_irq_delivered_vector(vcpu_t *v)                { (void)v; return -1; }

/* ── guest memory: no slots to keep — only the model the JIT and the devices read (guest_pages[] · perms ·
 *    the above-RAM himap), which the KVM backend mirrors from these same calls (kvm_remap_page_impl). ── */
static UINT8 perm_bits(BOOLEAN r, BOOLEAN w, BOOLEAN x)
{ return (UINT8)((r ? GUEST_PERM_R : 0) | (w ? GUEST_PERM_W : 0) | (x ? GUEST_PERM_X : 0)); }
static void s_set_page_perm(vcpu_t *v, UINT64 g, BOOLEAN r, BOOLEAN w, BOOLEAN x)
{ (void)v; guest_mem_track_perm(g, r, w, x); }
static void s_remap_page(vcpu_t *v, UINT64 g, UINT64 h, BOOLEAN r, BOOLEAN w, BOOLEAN x)
{
    (void)v;
    if ((g >> GUEST_PAGE_SHIFT) < g_guest_num_pages) guest_pages[g >> GUEST_PAGE_SHIFT] = (UINT8 *)(UINTN)(h & ~0xFFFull);
    else guest_himap_note(g, h, perm_bits(r, w, x));
    guest_mem_track_perm(g, r, w, x);
}
static void s_map_region(vcpu_t *v, UINT32 i, UINT64 g, UINT64 h, UINT64 sz, BOOLEAN en) { (void)v; (void)i; (void)g; (void)h; (void)sz; (void)en; }   /* KVM slot only — the JIT maps the LFB through its own mirror */

/* ── FPU: the JIT runs on this buffer; there is no second copy to migrate ── */
static UINT8 *s_fpu_area(vcpu_t *v) { return SV(v)->fxsave; }
static void   s_fpu_nop(vcpu_t *v)  { (void)v; }   /* non-NULL: iops_save_hw_state then takes this image (§snap-fpu) */

/* ── snapshot exchange blob (vm.h HWST_*) — same fields as kvm_save_hw_state ── */
static void s_save_hw_state(vcpu_t *v, void *buf)
{
    soft_vcpu_t *s = SV(v);
    UINT8 *p = (UINT8 *)buf;
    memset(p, 0, HWST_FPU + 512);
    for (int i = VM_SEG_ES; i <= VM_SEG_TR; i++) {
        hwst_seg_t *d = (hwst_seg_t *)(p + HWST_SEG(i));
        d->selector = s->seg[i].selector; d->attrib = s->seg[i].attrib;
        d->limit = s->seg[i].limit; d->base = s->seg[i].base;
    }
    p[HWST_CPL] = s->cpl;
    *(UINT64 *)(p + HWST_EFER)   = s->efer;
    *(UINT64 *)(p + HWST_CR2)    = s->cr2;
    *(UINT64 *)(p + HWST_CR4)    = s->cr4;
    *(UINT64 *)(p + HWST_CR3)    = s->cr3;
    *(UINT64 *)(p + HWST_CR0)    = s->cr0;
    *(UINT64 *)(p + HWST_DR7)    = s->dr7;
    *(UINT64 *)(p + HWST_DR6)    = s->dr6;
    *(UINT64 *)(p + HWST_RFLAGS) = s->rflags;
    *(UINT64 *)(p + HWST_RIP)    = s->rip;
    *(UINT64 *)(p + HWST_RSP)    = s->rsp;
    *(UINT64 *)(p + HWST_RAX)    = s->rax;
    memcpy(p + HWST_FPU, s->fxsave, 512);
}
static void s_load_hw_state(vcpu_t *v, const void *buf)
{
    soft_vcpu_t *s = SV(v);
    const UINT8 *p = (const UINT8 *)buf;
    for (int i = VM_SEG_ES; i <= VM_SEG_TR; i++) {
        const hwst_seg_t *d = (const hwst_seg_t *)(p + HWST_SEG(i));
        s_set_seg(v, i, (vm_seg_t){ .selector = d->selector, .attrib = d->attrib, .limit = d->limit, .base = d->base });
    }
    s->cpl    = p[HWST_CPL] & 3u;
    s->efer   = *(const UINT64 *)(p + HWST_EFER);
    s->cr2    = *(const UINT64 *)(p + HWST_CR2);
    s->cr4    = *(const UINT64 *)(p + HWST_CR4);
    s->cr3    = *(const UINT64 *)(p + HWST_CR3);
    s->cr0    = *(const UINT64 *)(p + HWST_CR0);
    s->dr7    = *(const UINT64 *)(p + HWST_DR7);
    s->dr6    = *(const UINT64 *)(p + HWST_DR6);
    s->rflags = *(const UINT64 *)(p + HWST_RFLAGS);
    s->rip    = *(const UINT64 *)(p + HWST_RIP);
    s->rsp    = *(const UINT64 *)(p + HWST_RSP);
    s->rax    = *(const UINT64 *)(p + HWST_RAX);
    const UINT8 *fx = p + HWST_FPU;
    BOOLEAN allzero = TRUE;                              /* §fxsave-all-zero — same rule as kvm_load_hw_state */
    for (UINT32 i = 0; i < 512 && allzero; i++) if (fx[i]) allzero = FALSE;
    if (allzero) {
        memset(s->fxsave, 0, 512);
        *(UINT16 *)(s->fxsave + 0)  = 0x037F;
        *(UINT32 *)(s->fxsave + 24) = 0x00001F80;
        *(UINT32 *)(s->fxsave + 28) = 0x0000FFFF;
        serial_printf("[SNAP] ★ fxsave image is all-zero — installing the FNINIT default\n");
    } else memcpy(s->fxsave, fx, 512);
}

/* ── the one thing it cannot do ── */
static void s_vmrun(vcpu_t *v)
{
    serial_printf("[soft] ★★VM 스텝이 불렸다 — 하이퍼바이저 없음 (@ %x:%x).  여기 오기 전에 vcpu.c 가 멈춰야 한다\n",
                  (UINT64)SV(v)->seg[VM_SEG_CS].selector, SV(v)->rip);
    abort();
}
static vm_exit_t s_get_exit_reason(vcpu_t *v) { (void)v; return VM_EXIT_UNKNOWN; }
static UINT64 s_get_raw_exit(vcpu_t *v)       { (void)v; return 0; }
static const UINT8 *s_ctrl_area(vcpu_t *v, UINTN *len) { (void)v; if (len) *len = 0; return NULL; }

/* The host interrupt window (an SVM/VMX gate on bare metal · a no-op under KVM): nothing to open here either.  vcpu.c
 * calls it unguarded — in the UI-pause loop too, so a soft run died at the first pause (debug console · Setup ·
 * Snapshot Manager) on the NULL (found 2026-11-26 on Windows). */
static void s_host_intr(vcpu_t *v) { (void)v; }

static const vm_ops_t soft_ops = {
    .enable_host_intr = s_host_intr, .disable_host_intr = s_host_intr,
    .get_rax = s_get_rax, .set_rax = s_set_rax,
    .get_rsp = s_get_rsp, .set_rsp = s_set_rsp,
    .get_rip = s_get_rip, .set_rip = s_set_rip,
    .get_rflags = s_get_rflags, .set_rflags = s_set_rflags,
    .get_gpr = s_get_gpr, .set_gpr = s_set_gpr,
    .get_cr0 = s_get_cr0, .set_cr0 = s_set_cr0,
    .get_cr3 = s_get_cr3, .set_cr3 = s_set_cr3,
    .get_cr4 = s_get_cr4, .set_cr4 = s_set_cr4,
    .get_cr2 = s_get_cr2, .set_cr2 = s_set_cr2,
    .get_fault_addr = s_get_fault_addr,
    .get_seg = s_get_seg, .set_seg = s_set_seg,
    .get_dr6 = s_get_dr6, .set_dr6 = s_set_dr6,
    .get_dr7 = s_get_dr7, .set_dr7 = s_set_dr7,
    .sync_dr = s_sync_dr,
    .inject_event = s_inject_event,
    .raise_smi = s_raise_smi,
    .read_msr = s_read_msr, .write_msr = s_write_msr,
    .msrs_get = s_msrs_get, .msrs_set = s_msrs_set,
    .vmrun = s_vmrun,
    .get_exit_reason = s_get_exit_reason,
    .get_raw_exit = s_get_raw_exit,
    .save_hw_state = s_save_hw_state, .load_hw_state = s_load_hw_state,
    .fpu_area = s_fpu_area, .fpu_load = s_fpu_nop, .fpu_store = s_fpu_nop,
    .backend_id = VM_BACKEND_KVM,          /* blob + attrib encoding are KVM's — snapshots cross over */
    .set_page_perm = s_set_page_perm, .remap_page = s_remap_page, .map_region = s_map_region,
    .request_irq_window = s_request_irq_window, .clear_irq_window = s_clear_irq_window,
    .irq_injectable = s_irq_injectable,
    .defers_irq_ack = TRUE,
    .irq_delivered_vector = s_irq_delivered_vector,
    .get_event = s_get_event, .set_event = s_set_event,
    .get_pending_vintr = s_get_pending_vintr, .set_pending_vintr = s_set_pending_vintr,
    .clear_intr_state = s_clear_intr_state,
    .get_int_shadow = s_get_int_shadow, .set_int_shadow = s_set_int_shadow,
    .get_cpl = s_get_cpl, .set_cpl = s_set_cpl,
    .seg_db_bit = 10,
    .seg_attrib_is_hwst = TRUE,
    .ctrl_area = s_ctrl_area,
};

/* Power-on state = KVM's vCPU reset + kvm_backend_create_vcpu's CS:IP. */
int soft_backend_create_vcpu(vcpu_t *v, UINT16 cs_sel, UINT64 cs_base, UINT64 ip)
{
    soft_vcpu_t *s = (soft_vcpu_t *)calloc(1, sizeof *s);
    if (!s) return -1;
    const vm_seg_t data = { .selector = 0, .attrib = 0x93, .limit = 0xFFFF, .base = 0 };
    for (int i = VM_SEG_ES; i <= VM_SEG_GS; i++) s->seg[i] = data;
    s->seg[VM_SEG_CS]   = (vm_seg_t){ .selector = cs_sel, .attrib = 0x9B, .limit = 0xFFFF, .base = cs_base };
    s->seg[VM_SEG_GDTR] = (vm_seg_t){ .limit = 0xFFFF };
    s->seg[VM_SEG_IDTR] = (vm_seg_t){ .limit = 0xFFFF };
    s->seg[VM_SEG_LDTR] = (vm_seg_t){ .attrib = 0x82, .limit = 0xFFFF };
    s->seg[VM_SEG_TR]   = (vm_seg_t){ .attrib = 0x8B, .limit = 0xFFFF };
    s->rip = ip; s->rflags = 0x2;
    s->cr0 = 0x60000010ull;
    s->dr6 = 0xFFFF0FF0ull; s->dr7 = 0x400ull;
    *(UINT16 *)(s->fxsave + 0)  = 0x037F;
    *(UINT32 *)(s->fxsave + 24) = 0x00001F80;
    *(UINT32 *)(s->fxsave + 28) = 0x0000FFFF;
    v->ops = &soft_ops;
    v->backend = s;
    return 0;
}

const vm_ops_t *soft_backend_ops(void) { return &soft_ops; }
