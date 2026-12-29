/*
 * §vapic — see vapic.h.  A port of QEMU hw/i386/vapic.c (docs/ref/qemu-master/hw/i386/vapic.c · same names where the
 * function is the same), on our LAPIC (lapic.c), port I/O and guest memory.  Differences from QEMU, each for a reason:
 *
 *   · The ROM is assembled with the userspace-irqchip hypercall («nop; outl %eax,$0x7e») and its TPR record is
 *     page-aligned (kvmvapic.S header) — so no patch_hypercalls at run time.
 *   · Only the ROM's TPR record area is made writable over PAM (shadow_force_ram · QEMU maps the whole ROM).  The rest
 *     of the ROM is written by us only (relocation · NOP-ing «reenable_vtpr»), through guest memory directly.
 *   · The faulting instruction is looked for both AT and BEFORE the reported RIP: KVM leaves RIP at an MMIO read (the
 *     emulator completes it on the next KVM_RUN) but past an MMIO write; QEMU's KVM path sees only «after».  Every
 *     match is checked against the page tables (its operand must map to the APIC's TPR) before anything is patched.
 *   · «reenable_vtpr» (OUT 7Eh, 8-bit) is NOP-ed at RIP or RIP-2, whichever holds the bytes E6 7E.
 *   · No KVM_TPR_ACCESS_REPORTING / CR8 paths (in-kernel APIC only) and no MP handlers (uniprocessor).
 *
 * Guest linear memory is read through the guest's page tables (CR3 · 32-bit or PAE · 4 KB / large pages) by a small
 * walker here; writes go through mem_write8 (the JIT's code-write guard sees them — §smc-guard).
 *
 * Snapshot 'VAPC' v1: the state below.  The ROM's bytes, the TPR record and the patched kernel code are guest memory
 * (shadow DRAM · RAM) and travel with it.
 *
 * QEMU vapic.c: Copyright (C) 2007-2008 Qumranet Technologies, 2012 Jan Kiszka, Siemens AG (GPL-2.0-or-later).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "guest/irq/vapic.h"
#include "guest/irq/lapic.h"
#include "guest/chipset/shadow.h"
#include "guest/command.h"        /* mem_read* · mem_write8 */
#include "guest/ioport.h"
#include "guest/machine.h"
#include "guest/cpu/x86/jit/jit_engine.h"   /* jit_is_executing */
#include "guest/cpu/x86/cpu_mode.h"        /* vcpu_cpu */
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "vm.h"

#include "../../../build/kvmvapic.inc"

#define VAPIC_IO_PORT      0x7E
#define VAPIC_CPU_SHIFT    7
#define ROM_BLOCK_SIZE     512
#define ROM_BLOCK_MASK     (~(UINT32)(ROM_BLOCK_SIZE - 1))
#define APIC_TPR_PHYS      0xFEE00080u

enum { VAPIC_INACTIVE = 0, VAPIC_ACTIVE = 1, VAPIC_STANDBY = 2 };
enum { TPR_ACCESS_READ = 0, TPR_ACCESS_WRITE = 1 };

typedef struct __attribute__((packed)) {
    UINT32 set_tpr;
    UINT32 set_tpr_eax;
    UINT32 get_tpr[8];
    UINT32 get_tpr_stack;
} vapic_handlers_t;

typedef struct __attribute__((packed)) {
    char   signature[8];
    UINT32 vaddr;
    UINT32 fixup_start;
    UINT32 fixup_end;
    UINT32 vapic_vaddr;
    UINT32 vapic_size;
    UINT32 vcpu_shift;
    UINT32 real_tpr_addr;
    vapic_handlers_t up;
    vapic_handlers_t mp;
} guest_rom_state_t;

typedef struct {
    UINT32 state;
    UINT32 rom_state_paddr;
    UINT32 rom_state_vaddr;
    UINT32 vapic_paddr;          /* this CPU's TPR record (QEMU: VAPICROMState.vapic_paddr, then the apic's) */
    UINT32 real_tpr_addr;        /* the guest's linear address of the APIC TPR */
    UINT32 ram_lo, ram_size;     /* the forced-DRAM range (shadow_force_ram) */
} vapic_state_t;

static vapic_state_t     s;
static guest_rom_state_t g_rom;            /* a copy of the ROM's state block */
static BOOLEAN           g_on;             /* vapic_init ran with the ROM published (vapic_wanted) */
static BOOLEAN           g_report;         /* «TPR access reporting» — after the ROM announced itself */
static UINT64            g_patched, g_reenabled, g_polls, g_eval_fail;

static snapshot_device_ops_t vapic_snap_ops;

/* A board with a local APIC, and the knob not 0.  Pure — fw_cfg asks before vapic_init runs. */
static BOOLEAN vapic_wanted(void)
{
    if (!machine_get()->has_lapic) return FALSE;
    const char *e = getenv("VAPIC");
    return !(e && atoi(e) == 0);
}

const UINT8 *vapic_rom(UINT32 *len)
{
    BOOLEAN on = vapic_wanted();
    *len = on ? kvmvapic_blob_len : 0;
    return on ? kvmvapic_blob : NULL;
}

/* ------------------------------------------------------------------ */
/* Guest memory — physical (mem_*) and linear (through the page tables) */
/* ------------------------------------------------------------------ */

static void phys_read(UINT32 gpa, void *buf, UINT32 n)
{
    UINT8 *b = buf;
    for (UINT32 i = 0; i < n; i++) b[i] = mem_read8(gpa + i);
}
static void phys_write(UINT32 gpa, const void *buf, UINT32 n)
{
    const UINT8 *b = buf;
    for (UINT32 i = 0; i < n; i++) mem_write8(gpa + i, b[i]);
}

/* cpu_get_phys_page_debug: linear → physical for the current CR3.  FALSE = not present. */
static BOOLEAN lin2phys(UINT32 lin, UINT64 *gpa)
{
    UINT64 cr0 = vcpu_cr0(vcpu), cr3 = vcpu_cr3(vcpu), cr4 = vcpu_cr4(vcpu);
    if (!(cr0 & 0x80000000u)) { *gpa = lin; return TRUE; }
    if (cr4 & 0x20) {                                          /* PAE */
        UINT64 pdpte = mem_read64((UINT32)(cr3 & 0xFFFFFFE0u) + ((lin >> 30) & 3) * 8);
        if (!(pdpte & 1)) return FALSE;
        UINT64 pde = mem_read64((UINT32)(pdpte & 0xFFFFFF000ull) + ((lin >> 21) & 0x1FF) * 8);
        if (!(pde & 1)) return FALSE;
        if (pde & 0x80) { *gpa = (pde & 0xFFFE00000ull) | (lin & 0x1FFFFF); return TRUE; }
        UINT64 pte = mem_read64((UINT32)(pde & 0xFFFFFF000ull) + ((lin >> 12) & 0x1FF) * 8);
        if (!(pte & 1)) return FALSE;
        *gpa = (pte & 0xFFFFFF000ull) | (lin & 0xFFF);
        return TRUE;
    }
    UINT32 pde = mem_read32((UINT32)(cr3 & 0xFFFFF000u) + (lin >> 22) * 4);
    if (!(pde & 1)) return FALSE;
    if ((pde & 0x80) && (cr4 & 0x10)) { *gpa = (pde & 0xFFC00000u) | (lin & 0x3FFFFF); return TRUE; }
    UINT32 pte = mem_read32((pde & 0xFFFFF000u) + ((lin >> 12) & 0x3FF) * 4);
    if (!(pte & 1)) return FALSE;
    *gpa = (pte & 0xFFFFF000u) | (lin & 0xFFF);
    return TRUE;
}

/* cpu_memory_rw_debug.  Byte by byte so a page boundary is walked again.  FALSE = a page not present. */
static BOOLEAN lin_rw(UINT32 lin, void *buf, UINT32 n, BOOLEAN write)
{
    UINT8 *b = buf;
    for (UINT32 i = 0; i < n; i++) {
        UINT64 gpa;
        if (!lin2phys(lin + i, &gpa) || gpa >> 32) return FALSE;
        if (write) mem_write8((UINT32)gpa, b[i]);
        else       b[i] = mem_read8((UINT32)gpa);
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* The ROM's state block                                               */
/* ------------------------------------------------------------------ */

static void read_guest_rom_state(void)  { phys_read(s.rom_state_paddr, &g_rom, sizeof g_rom); }
static void write_guest_rom_state(void) { phys_write(s.rom_state_paddr, &g_rom, sizeof g_rom); }

static void update_guest_rom_state(void)
{
    read_guest_rom_state();
    g_rom.real_tpr_addr = s.real_tpr_addr;
    g_rom.vcpu_shift = VAPIC_CPU_SHIFT;
    write_guest_rom_state();
}

/* After hibernation there is no instruction to learn the TPR's linear address from: find the APIC's mapping. */
static int find_real_tpr_addr(void)
{
    if (s.state == VAPIC_ACTIVE) return 0;
    for (UINT32 addr = 0xFFFFF000u; addr >= 0x80000000u; addr -= 0x1000) {
        UINT64 pa;
        if (!lin2phys(addr, &pa) || pa != (APIC_TPR_PHYS & ~0xFFFu)) continue;
        s.real_tpr_addr = addr + 0x80;
        update_guest_rom_state();
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Instruction analysis · patching                                     */
/* ------------------------------------------------------------------ */

#define TPR_INSTR_ABS_MODRM        0x1
#define TPR_INSTR_MATCH_MODRM_REG  0x2

typedef struct {
    UINT8  opcode, modrm_reg;
    UINT32 flags;
    int    access;
    UINT32 length, addr_offset;
} tpr_instr_t;

/* must be sorted by length, shortest first (QEMU) */
static const tpr_instr_t tpr_instr[] = {
    { 0xa1, 0, 0,                                               TPR_ACCESS_READ,  5,  1 },  /* mov abs → eax */
    { 0xa3, 0, 0,                                               TPR_ACCESS_WRITE, 5,  1 },  /* mov eax → abs */
    { 0x89, 0, TPR_INSTR_ABS_MODRM,                             TPR_ACCESS_WRITE, 6,  2 },  /* mov r32 → r/m32 */
    { 0x8b, 0, TPR_INSTR_ABS_MODRM,                             TPR_ACCESS_READ,  6,  2 },  /* mov r/m32 → r32 */
    { 0xff, 6, TPR_INSTR_ABS_MODRM | TPR_INSTR_MATCH_MODRM_REG, TPR_ACCESS_READ,  6,  2 },  /* push r/m32 */
    { 0xc7, 0, TPR_INSTR_ABS_MODRM | TPR_INSTR_MATCH_MODRM_REG, TPR_ACCESS_WRITE, 10, 2 },  /* mov imm32 → r/m32 */
};
#define N_TPR_INSTR ((int)(sizeof tpr_instr / sizeof tpr_instr[0]))

static UINT8   modrm_reg(UINT8 m)   { return (m >> 3) & 7; }
static BOOLEAN is_abs_modrm(UINT8 m) { return (m & 0xc7) == 0x05; }
static BOOLEAN opcode_matches(const UINT8 *op, const tpr_instr_t *in)
{
    return op[0] == in->opcode &&
           (!(in->flags & TPR_INSTR_ABS_MODRM) || is_abs_modrm(op[1])) &&
           (!(in->flags & TPR_INSTR_MATCH_MODRM_REG) || modrm_reg(op[1]) == in->modrm_reg);
}

/* Is there a TPR access instruction of this kind at ip, whose operand maps to the APIC's TPR?  → its operand. */
static BOOLEAN instr_at(UINT32 ip, const tpr_instr_t *in, UINT32 *tpr_lin)
{
    UINT8 op[2];
    UINT32 a;
    UINT64 pa;
    if (!lin_rw(ip, op, 2, FALSE) || !opcode_matches(op, in)) return FALSE;
    if (!lin_rw(ip + in->addr_offset, &a, 4, FALSE) || (a & 0xfff) != 0x80) return FALSE;
    if (!lin2phys(a, &pa) || pa != APIC_TPR_PHYS) return FALSE;     /* ★ours: the operand really is the TPR */
    *tpr_lin = a;
    return TRUE;
}

static int evaluate_tpr_instruction(UINT32 *pip, int access)
{
    UINT32 ip = *pip, tpr = 0;
    if ((ip & 0xf0000000u) != 0x80000000u && (ip & 0xf0000000u) != 0xe0000000u) return -1;
    /* Early Windows 2003 SMP initialisation runs a patchable «mov imm32, r/m32» with ESP = 0 (QEMU). */
    if ((UINT32)vcpu_rsp(vcpu) == 0) return -1;
    /* KVM: at the instruction (MMIO read) or just past it (MMIO write) — try the access's own side first. */
    for (int pass = 0; pass < 2; pass++) {
        BOOLEAN before = (pass == 0) == (access == TPR_ACCESS_WRITE);
        for (int i = 0; i < N_TPR_INSTR; i++) {
            const tpr_instr_t *in = &tpr_instr[i];
            if (in->access != access) continue;
            UINT32 at = before ? ip - in->length : ip;
            if (instr_at(at, in, &tpr)) { ip = at; goto instruction_ok; }
        }
    }
    return -1;

instruction_ok:
    s.real_tpr_addr = tpr;
    update_guest_rom_state();
    *pip = ip;
    return 0;
}

static int update_rom_mapping(UINT32 ip)
{
    if (s.state == VAPIC_ACTIVE) return 0;
    if (s.state == VAPIC_INACTIVE) return -1;              /* the ROM never ran (missing ROM?) */

    /* the ROM's linear address: XP maps low physical memory at 80000000h */
    UINT32 rom_state_vaddr = s.rom_state_paddr + (ip & 0xf0000000u);
    UINT64 paddr;
    if (!lin2phys(rom_state_vaddr, &paddr) || paddr != s.rom_state_paddr) return -1;
    read_guest_rom_state();
    if (memcmp(g_rom.signature, "kvm aPiC", 8) != 0) return -1;
    s.rom_state_vaddr = rom_state_vaddr;

    if (rom_state_vaddr == g_rom.vaddr) return 0;           /* already relocated */
    for (UINT32 pos = g_rom.fixup_start; pos < g_rom.fixup_end; pos += 4) {
        UINT32 offset = mem_read32((UINT32)paddr + pos - g_rom.vaddr);
        UINT32 patch  = mem_read32((UINT32)paddr + offset);
        patch += rom_state_vaddr - g_rom.vaddr;
        phys_write((UINT32)paddr + offset, &patch, 4);
    }
    read_guest_rom_state();
    s.vapic_paddr = (UINT32)paddr + g_rom.vapic_vaddr - g_rom.vaddr;
    return 0;
}

/* The unique processor number from 32-bit XP / 2003's KPCR (FS:0) — and the check that this is the guest we think. */
static int get_kpcr_number(void)
{
    struct __attribute__((packed)) { UINT8 fill1[0x1c]; UINT32 self; UINT8 fill2[0x31]; UINT8 number; } kpcr;
    UINT32 fs = (UINT32)vcpu_seg_base(vcpu, VM_SEG_FS);
    if (!lin_rw(fs, &kpcr, sizeof kpcr, FALSE) || kpcr.self != fs) return -1;
    return kpcr.number;
}

/* ★ours — NOP every UP handler's «reenable_vtpr» (OUT 7Eh, 8-bit) now, instead of lazily from the HV engine's first
 * run of each (vapic_write8).  A handler that first runs on the JIT would otherwise exit to the port handler on every
 * TPR access forever (QEMU leaves them for TCG too, its IP being inaccurate there).  The OUT's places, from kvmvapic.S:
 * the first instruction of each up_get_tpr_* · up_set_tpr after pushf / push eax / push ebx.  Each is checked to hold
 * E6 7E; they stay in a fresh ROM, so the hibernation path (a patched kernel calling a re-initialised ROM) still works. */
static void nop_reenable_outs(void)
{
    read_guest_rom_state();
    const vapic_handlers_t *h = &g_rom.up;
    UINT32 at[10];
    int n = 0;
    for (int i = 0; i < 8; i++) if (i != 4) at[n++] = h->get_tpr[i];     /* [4] = ESP: none */
    at[n++] = h->get_tpr_stack;
    at[n++] = h->set_tpr + 3;
    for (int i = 0; i < n; i++) {
        UINT32 pa = at[i] - s.rom_state_vaddr + s.rom_state_paddr;
        if (pa < 0xC0000 || pa >= 0xF0000) continue;
        if (mem_read8(pa) == 0xE6 && mem_read8(pa + 1) == VAPIC_IO_PORT) { mem_write8(pa, 0x66); mem_write8(pa + 1, 0x90); }
    }
}

static int vapic_enable(void)
{
    int cpu_number = get_kpcr_number();
    if (cpu_number < 0) return -1;
    UINT32 vapic_paddr = s.vapic_paddr + ((UINT32)cpu_number << VAPIC_CPU_SHIFT);
    mem_write8(vapic_paddr + 4, 1);                          /* VAPICState.enabled */
    lapic_vapic_set(vapic_paddr, TRUE);
    if (s.state != VAPIC_ACTIVE) nop_reenable_outs();
    if (s.state != VAPIC_ACTIVE)
        serial_printf("[VAPIC] active — TPR record %x · ROM state %x at %x · TPR at %x\n", (UINT64)vapic_paddr,
                      (UINT64)s.rom_state_paddr, (UINT64)s.rom_state_vaddr, (UINT64)s.real_tpr_addr);
    s.state = VAPIC_ACTIVE;
    return 0;
}

static void patch_call(UINT32 ip, UINT32 target)
{
    UINT8 b[5] = { 0xe8 };                                   /* call near */
    UINT32 off = target - ip - 5;
    memcpy(b + 1, &off, 4);
    lin_rw(ip, b, 5, TRUE);
}

static void patch_instruction(UINT32 ip)
{
    const vapic_handlers_t *h = &g_rom.up;                   /* uniprocessor */
    UINT8 op[2], b;
    UINT32 imm32 = 0;
    if (!lin_rw(ip, op, 2, FALSE)) return;
    switch (op[0]) {
    case 0x89: b = 0x50 + modrm_reg(op[1]); lin_rw(ip, &b, 1, TRUE); patch_call(ip + 1, h->set_tpr); break;   /* push reg */
    case 0x8b: b = 0x90;                    lin_rw(ip, &b, 1, TRUE); patch_call(ip + 1, h->get_tpr[modrm_reg(op[1])]); break;
    case 0xa1: patch_call(ip, h->get_tpr[0]);  break;
    case 0xa3: patch_call(ip, h->set_tpr_eax); break;
    case 0xc7:                                               /* push imm32 · call set_tpr */
        b = 0x68; lin_rw(ip + 6, &imm32, 4, FALSE);
        lin_rw(ip, &b, 1, TRUE); lin_rw(ip + 1, &imm32, 4, TRUE);
        patch_call(ip + 5, h->set_tpr);
        break;
    case 0xff: b = 0x50; lin_rw(ip, &b, 1, TRUE); patch_call(ip + 1, h->get_tpr_stack); break;   /* push eax */
    default: return;
    }
    g_patched++;
    serial_printf("[VAPIC] patched %02x at %x (#%lu)\n", (UINT64)op[0], (UINT64)ip, g_patched);
}

BOOLEAN vapic_tpr_patchable(UINT32 gpa)
{
    return g_report && (gpa & ~3u) == (UINT32)((lapic_base_msr() & 0xFFFFF000ull) + 0x80);
}
/* the TPR dword HV patches (as above) · 0xFFFFFFFF while it does not — the Hybrid meter's JIT thunk compares against it */
UINT32 vapic_tpr_gpa(void)
{
    return g_report ? (UINT32)((lapic_base_msr() & 0xFFFFF000ull) + 0x80) : 0xFFFFFFFFu;
}

/* «The HV engine» = the vCPU's model is HV_ONLY (HYBRID's HV half included) and the JIT is not running the access.
 * ★§vapic-leaf (2026-12-15) — `!jit_is_executing()` alone is not it: on the JIT engine an instruction the JIT does not
 * cover runs as a one-step HV «leaf» (V86 pushf/cli/sti/iret · [jit-gap]), and that step is not «the JIT executing».
 * The leaf's KVM_RUN ran on into XP's HAL (halaacpi) and met the TPR read at 806f2282, our lapic.c reported it, and the
 * HAL was patched in the middle of a JIT window: XP setup of 삼국지공명전 (Voodoo3 · HYBRID) STOP 0xE1 / 0x0A 9 runs of 9,
 * freeze on JIT_ONLY; refusing the leaf's patch alone (VAPIC still on): 2 of 2 fine.  What exactly the leaf patch
 * breaks is open — QEMU's TCG path stops every vCPU and flushes translations to patch, our JIT has no such step. */
static BOOLEAN on_hv_engine(void)
{
    return vcpu_cpu() == VCPU_CPU_HV_ONLY && !jit_is_executing();
}

void vapic_tpr_access(BOOLEAN write)
{
    if (!g_report || !on_hv_engine()) return;                /* the HV engine only (vapic.h · §vapic-leaf) */
    UINT32 ip = (UINT32)vcpu_rip(vcpu);
    int access = write ? TPR_ACCESS_WRITE : TPR_ACCESS_READ;
    if (evaluate_tpr_instruction(&ip, access) < 0) {
        if (g_eval_fail++ < 8)
            serial_printf("[VAPIC] TPR %a at rip %x — no patchable instruction\n", write ? "write" : "read",
                          (UINT64)(UINT32)vcpu_rip(vcpu));
        if (s.state == VAPIC_ACTIVE) vapic_enable();
        return;
    }
    if (update_rom_mapping(ip) < 0) return;
    if (vapic_enable() < 0) return;
    patch_instruction(ip);
}

/* ------------------------------------------------------------------ */
/* Port 7Eh — the ROM's hypercalls                                     */
/* ------------------------------------------------------------------ */

static int vapic_prepare(void)
{
    /* vapic_map_rom_writable: the TPR record area only (file header) */
    read_guest_rom_state();
    UINT32 lo = s.rom_state_paddr + g_rom.vapic_vaddr - g_rom.vaddr;     /* not yet relocated: ROM-relative offsets */
    if (g_rom.vapic_size == 0 || g_rom.vapic_size > 0x10000) return -1;
    s.ram_lo = lo; s.ram_size = g_rom.vapic_size;
    shadow_force_ram(s.ram_lo, s.ram_size);
    g_report = TRUE;                                         /* vapic_enable_tpr_reporting(true) */
    return 0;
}

/* The ROM block the announcing code runs in.  QEMU: (CS.base + EIP) & ~511 — SeaBIOS far-calls a ROM at ROMSEG:0003. */
static UINT32 find_rom_block(UINT16 state_off)
{
    UINT32 cand = (UINT32)(vcpu_seg_base(vcpu, VM_SEG_CS) + (vcpu_rip(vcpu) & 0xFFFF)) & ROM_BLOCK_MASK;
    char sig[8];
    phys_read(cand + state_off, sig, 8);
    if (mem_read16(cand) == 0xAA55 && memcmp(sig, "kvm aPiC", 8) == 0) return cand;
    for (UINT32 a = 0xC0000; a < 0xF0000; a += ROM_BLOCK_SIZE) {       /* the engine's CS/EIP were not exact */
        if (mem_read16(a) != 0xAA55) continue;
        phys_read(a + state_off, sig, 8);
        if (memcmp(sig, "kvm aPiC", 8) == 0) return a;
    }
    return 0;
}

static void vapic_write16(UINT16 port, UINT16 data)
{
    (void)port;
    /* Report the option ROM's initialisation: data = the state block's offset in the ROM. */
    if (s.state == VAPIC_INACTIVE) {
        UINT32 rom = find_rom_block(data);
        if (!rom) { serial_printf("[VAPIC] ROM announce %x — ROM not found\n", (UINT64)data); return; }
        s.rom_state_paddr = rom + data;
        s.state = VAPIC_STANDBY;
    }
    if (vapic_prepare() < 0) {
        s.state = VAPIC_INACTIVE;
        s.rom_state_paddr = 0;
        return;
    }
    serial_printf("[VAPIC] ROM at %x (state %x) · TPR record area %x+%x\n", (UINT64)(s.rom_state_paddr & ROM_BLOCK_MASK),
                  (UINT64)s.rom_state_paddr, (UINT64)s.ram_lo, (UINT64)s.ram_size);
}

static void vapic_write8(UINT16 port, UINT8 v)
{
    (void)port; (void)v;
    /* «reenable_vtpr»: the first OUT of each handler.  NOP it (66 90) — the HV engine only, like QEMU (not TCG). */
    g_reenabled++;
    if (on_hv_engine()) {
        UINT32 eip = (UINT32)vcpu_rip(vcpu);
        UINT8 b[2];
        for (int back = 0; back <= 2; back += 2) {
            if (lin_rw(eip - back, b, 2, FALSE) && b[0] == 0xE6 && b[1] == VAPIC_IO_PORT) {
                static const UINT8 nop[2] = { 0x66, 0x90 };
                lin_rw(eip - back, (void *)nop, 2, TRUE);
                break;
            }
        }
    }
    if (s.state == VAPIC_ACTIVE) return;
    /* After a guest power cycle (hibernation): the ROM is fresh but the kernel still carries the patches. */
    if (update_rom_mapping((UINT32)vcpu_rip(vcpu)) < 0) return;
    if (find_real_tpr_addr() < 0) return;
    vapic_enable();
}

static void vapic_write32(UINT16 port, UINT32 v)
{
    (void)port; (void)v;
    g_polls++;
    lapic_vapic_poll();                                      /* apic_poll_irq */
}

static UINT8  vapic_read8(UINT16 port)  { (void)port; return 0xFF; }
static UINT16 vapic_read16(UINT16 port) { (void)port; return 0xFFFF; }
static UINT32 vapic_read32(UINT16 port) { (void)port; return 0xFFFFFFFFu; }

/* ------------------------------------------------------------------ */
/* Init · snapshot                                                     */
/* ------------------------------------------------------------------ */

void vapic_init(void)
{
    if (!machine_get()->has_lapic) return;
    if (!vapic_wanted()) { serial_print("[VAPIC] off (VAPIC=0)\n"); return; }
    g_on = TRUE;
    memset(&s, 0, sizeof s);
    ioport_set_write8 (VAPIC_IO_PORT, vapic_write8);
    ioport_set_write16(VAPIC_IO_PORT, vapic_write16);
    ioport_set_write32(VAPIC_IO_PORT, vapic_write32);
    ioport_set_read8  (VAPIC_IO_PORT, vapic_read8);
    ioport_set_read16 (VAPIC_IO_PORT, vapic_read16);
    ioport_set_read32 (VAPIC_IO_PORT, vapic_read32);
    snapshot_register(&vapic_snap_ops);
    serial_printf("[VAPIC] option ROM %u B (genroms/kvmvapic.bin)\n", (UINT64)kvmvapic_blob_len);
}

static UINT32 vapic_snap_size(void) { return (UINT32)sizeof(vapic_state_t); }
static void   vapic_snap_save(void *buf) { *(vapic_state_t *)buf = s; }

static EFI_STATUS vapic_snap_load(const void *buf, UINT32 size)
{
    if (size != sizeof(vapic_state_t)) return EFI_COMPROMISED_DATA;
    s = *(const vapic_state_t *)buf;
    /* vapic_post_load: the forced range · reporting · the LAPIC's record.  The record's bytes come back with the shadow
     * DRAM (loaded after this module — snapshot_register order), so no sync into it here. */
    shadow_force_ram(s.ram_size ? s.ram_lo : 0, s.ram_size);
    g_report = s.state != VAPIC_INACTIVE;
    lapic_vapic_set(s.state == VAPIC_ACTIVE ? s.vapic_paddr : 0, FALSE);
    /* g_rom is re-read from guest memory before each use (update_guest_rom_state · update_rom_mapping). */
    return EFI_SUCCESS;
}

int vapic_s3_save(void *file)
{
    const UINT8 on = g_on;
    if (fwrite(&on, 1, 1, (FILE *)file) != 1) return -1;
    return fwrite(&s, sizeof s, 1, (FILE *)file) == 1 ? 0 : -1;
}
int vapic_s3_load(void *file)
{
    UINT8 on; vapic_state_t st;
    if (fread(&on, 1, 1, (FILE *)file) != 1 || fread(&st, sizeof st, 1, (FILE *)file) != 1) return -1;
    if (!on || !g_on) return 0;
    (void)vapic_snap_load(&st, sizeof st);
    serial_printf("[S3] vapic back: state %u · record %x · forced %x+%x\n", (UINT64)s.state, (UINT64)s.vapic_paddr,
                  (UINT64)s.ram_lo, (UINT64)s.ram_size);
    return 0;
}

static snapshot_device_ops_t vapic_snap_ops = {
    .name        = "vapic",
    .magic       = 0x43504156U,    /* 'VAPC' */
    .version     = 1,
    .size        = vapic_snap_size,
    .fingerprint = NULL,
    .save        = vapic_snap_save,
    .load        = vapic_snap_load,
};

/* §vapic-hc (12-10) — QEMU patch_hypercalls: the ROM's IRQ poll («mov eax,1; nop; outl %eax,7Eh») becomes the KVM hypercall
 * (KVM_HC_VAPIC_POLL_IRQ — vmcall · vmmcall on an AMD host) while the KERNEL holds the local APIC (§split-irqchip): it then
 * ends inside KVM, no userspace exit (XP H3 copy: ~3.7 k exits/s).  Back to the port form whenever lapic.c holds it
 * (the JIT engine · leaf steps · a snapshot, whose RAM carries these bytes).  apic_bus.c calls this. */
BOOLEAN vapic_hypercall_mode(BOOLEAN kernel)
{
    if (!s.rom_state_paddr) return FALSE;
    const UINT32 rom = s.rom_state_paddr & ROM_BLOCK_MASK;
    UINT32 size = (UINT32)mem_read8(rom + 2) * 512u;
    if (size < 16 || rom + size > 0xF0000) return FALSE;
    static int amd = -1;
    if (amd < 0) { UINT32 a, b, c, d; __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0)); amd = b == 0x68747541u; }
    const UINT8 hc[3]  = { 0x0F, 0x01, amd ? 0xD9 : 0xC1 };
    const UINT8 out[3] = { 0x90, 0xE7, VAPIC_IO_PORT };
    static const UINT8 mov[5] = { 0xB8, 0x01, 0x00, 0x00, 0x00 };
    for (UINT32 pos = 0; pos + 8 <= size; pos++) {
        UINT8 b[8];
        phys_read(rom + pos, b, 8);
        if (memcmp(b, mov, 5)) continue;
        BOOLEAN is_out = !memcmp(b + 5, out, 3), is_hc = b[5] == 0x0F && b[6] == 0x01 && (b[7] == 0xC1 || b[7] == 0xD9);
        if (!is_out && !is_hc) continue;
        const UINT8 *want = kernel ? hc : out;
        if (memcmp(b + 5, want, 3)) phys_write(rom + pos + 5, want, 3);
    }
    return TRUE;
}
