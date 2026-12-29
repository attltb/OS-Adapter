/*
 * cpux_snap.c — 'CPUX' exchange module: the CPU state that hw_state has no
 * room for.  Closes M4's remaining gap.
 *
 * ★What was missing.  The exchange file carries the architectural CPU state in
 * a fixed 1 KB hw_state blob (segments, CRs, DRs, RFLAGS, RIP/RSP/RAX and a
 * 512-byte fxsave image).  MSRs, the SMM base and the TSC had nowhere to go.
 * 86Box had defined a 'CPUX' TLV for them and noted that OS Adapter needs the
 * same module; until now we neither wrote nor read it, so a file we wrote
 * resumed on 86Box with **86Box's own** MSRs, and vice versa.
 *
 * ═══ Why v2 re-cuts the layout ═══
 *
 * CPUX v1 was a byte-for-byte image of 86Box's internals — including its whole
 * `msr_t`, a ~60-field struct spanning IBM 386SLC, IDT WinChip, AMD K5/K6,
 * Pentium and Pentium Pro register sets.  Mirroring that struct here would be a
 * copy of another machine's private layout: it compiles, it looks right, and it
 * rots silently the first time either side adds a register
 * (feedback_a_copy_of_the_machine_rots_silently).  Worse, most of it is
 * unreachable on our CPU model, so we would be asserting zeros into fields we
 * know nothing about.
 *
 * v2 carries MSRs as a neutral **(index, value) list**.  Each axis maps its own
 * MSR state to and from that list, in its own source file, against its own
 * struct — so a renamed field is a compile error on the axis that renamed it,
 * not a silent zero three axes away.  This is D1 applied properly: the exchange
 * schema is ours, and the other axis marshals into it.
 *
 * ═══ What is NOT here, on purpose ═══
 *
 * 86Box's v1 also carried its x87 representation, `cpu_cur_status`/`use32`/
 * `stack32`/`oldcpl`, and its cycle accounting.  Those are that emulator's
 * internal caches, not guest state:
 *   - x87 travels in hw_state's fxsave image (the architectural format).
 *   - use32/stack32/oldcpl are DERIVED from the CS/SS descriptors we already
 *     carry, and must be re-derived on load.  Carrying them is how a load
 *     becomes a demolition: a stale `stack32 = 0` resumed a 32-bit protected
 *     mode guest with 16-bit stack semantics and cost a day.
 *   - cycle accounting is the receiving emulator's own scheduling.
 *
 * ═══ Which MSRs ═══
 *
 * Not "every index the CPU might have" — the honest size for the list is what a
 * real boot writes.  Measured with `DBG_CLASSES=MSR` over a cold boot of the
 * real-BIOS Win95 target: 31 distinct indices, almost entirely MTRRs
 * (0x200-0x20F, 0x250, 0x258, 0x259, 0x268-0x26F, 0x2FF) plus two our own model
 * owns (0x8B, 0x119).  The table below is that set plus the neighbours in the
 * same architectural groups, so a guest that touches one of them is covered
 * too.  An index whose read fails is simply not emitted — absence means "this
 * CPU has no such register", which is different from "its value is 0".
 */

#include "guest/cpu/x86/msr_emu.h"
#include "guest/cpu/x86/cpu_clock.h"   /* gtsc_write — §snap-tsc */
#include "tools/snapshot.h"
#include "tools/serial.h"
#include "vm.h"

extern vcpu_t *vcpu;

#define CPUX_VERSION 2U

#pragma pack(push, 1)
typedef struct {
    UINT64 tsc;          /* IA32_TIME_STAMP_COUNTER (0x10) */
    UINT32 smm_base;     /* IA32_SMBASE (0x9E); 0 = unknown, keep yours */
    UINT8  smm_in;       /* non-zero = the vCPU was inside SMM */
    UINT8  smm_line;     /* SMI# asserted */
    UINT8  pad[2];
    UINT32 msr_count;    /* entries following */
} cpux_hdr_t;

typedef struct {
    UINT32 index;
    UINT32 pad;
    UINT64 value;
} cpux_msr_ent_t;
#pragma pack(pop)

/* The indices we offer.  Order is stable so two saves of the same paused state
 * are byte-identical (the round-trip self-check compares bytes). */
static const UINT32 g_indices[] = {
    0x00000010,           /* TSC — also in the header, kept for self-description */
    0x0000001B,           /* APIC_BASE                                            */
    0x00000020, 0x0000002A, 0x0000002B, 0x00000033,   /* 2B = P4 EBC_SOFT_POWERON (C5) */
    0x00000079,           /* BIOS_UPDT_TRIG                                       */
    0x00000088, 0x00000089, 0x0000008A, 0x0000008B,
    0x000000C1, 0x000000C2,
    0x000000FE,           /* MTRRcap                                              */
    0x00000116, 0x00000118, 0x00000119, 0x0000011A, 0x0000011B, 0x0000011E,
    0x00000174, 0x00000175, 0x00000176,   /* SYSENTER CS/ESP/EIP                  */
    0x0000017B,           /* MCG_CTL                                              */
    0x00000186, 0x00000187,
    0x000001D9,           /* DEBUGCTL                                             */
    0x000001A0,           /* IA32_MISC_ENABLE (P4 · C5 — on a P6 machine KVM's)   */
    0x000001E0,           /* ROB_CR_BKUPTMPDR6                                    */
    /* MTRR variable range pairs */
    0x00000200, 0x00000201, 0x00000202, 0x00000203,
    0x00000204, 0x00000205, 0x00000206, 0x00000207,
    0x00000208, 0x00000209, 0x0000020A, 0x0000020B,
    0x0000020C, 0x0000020D, 0x0000020E, 0x0000020F,
    /* MTRR fixed ranges */
    0x00000250, 0x00000258, 0x00000259,
    0x00000268, 0x00000269, 0x0000026A, 0x0000026B,
    0x0000026C, 0x0000026D, 0x0000026E, 0x0000026F,
    0x00000277,           /* PAT                                                  */
    0x000002FF,           /* MTRRdefType                                          */
};
#define N_INDICES (sizeof g_indices / sizeof g_indices[0])

/* Read exactly the way a guest RDMSR would: our model owns some indices, the
 * rest live in the backend.  What we store is then what the guest reads. */
/* The same list is the JIT's MSR copy (run.c §msr-handoff) — what a guest can
 * observe is what has to move between the engines. */
const UINT32 *cpux_msr_indices(UINT32 *n) { *n = (UINT32)N_INDICES; return g_indices; }

static BOOLEAN cpux_read(UINT32 index, UINT64 *out)
{
    if (msr_emu_owns(index))
        return msr_emu_read(index, out);
    return vcpu && vcpu->ops->read_msr && vcpu->ops->read_msr(vcpu, index, out);
}

static BOOLEAN cpux_write(UINT32 index, UINT64 value)
{
    if (msr_emu_owns(index))
        return msr_emu_write(index, value);
    return vcpu && vcpu->ops->write_msr && vcpu->ops->write_msr(vcpu, index, value);
}

static UINT32 cpux_size(void)
{
    return (UINT32)(sizeof(cpux_hdr_t) + N_INDICES * sizeof(cpux_msr_ent_t));
}

static void cpux_save(void *buf)
{
    UINT8 *p = (UINT8 *)buf;
    for (UINTN i = 0; i < cpux_size(); i++) p[i] = 0;

    cpux_hdr_t     *h = (cpux_hdr_t *)p;
    cpux_msr_ent_t *e = (cpux_msr_ent_t *)(p + sizeof *h);

    if (!vcpu) return;

    UINT32 n = 0;
    for (UINTN i = 0; i < N_INDICES; i++) {
        UINT64 v = 0;
        if (!cpux_read(g_indices[i], &v)) continue;   /* no such register here */
        e[n].index = g_indices[i];
        e[n].pad   = 0;
        e[n].value = v;
        if (g_indices[i] == 0x10) h->tsc = v;
        if (g_indices[i] == 0x9E) h->smm_base = (UINT32)v;
        n++;
    }
    h->msr_count = n;

    /* SMM base lives outside the list because 86Box keeps it as a plain field,
     * not an MSR — asking for it as 0x9E only works where KVM exposes it. */
    { UINT64 sb = 0;
      if (cpux_read(0x9E, &sb)) h->smm_base = (UINT32)sb; }
}

static EFI_STATUS cpux_load(const void *buf, UINT32 size)
{
    if (size < sizeof(cpux_hdr_t)) {
        serial_printf("[SNAP] CPUX runt (%d B) — skipped\n", (UINT64)size);
        return EFI_SUCCESS;
    }
    const cpux_hdr_t     *h = (const cpux_hdr_t *)buf;
    const cpux_msr_ent_t *e = (const cpux_msr_ent_t *)((const UINT8 *)buf + sizeof *h);

    UINT32 avail = (size - (UINT32)sizeof *h) / (UINT32)sizeof *e;
    UINT32 n     = h->msr_count < avail ? h->msr_count : avail;

    UINT32 applied = 0, refused = 0;
    for (UINT32 i = 0; i < n; i++) {
        /* The TSC comes from the header (below), once — not from the list too. */
        if (e[i].index == 0x10) continue;
        if (cpux_write(e[i].index, e[i].value)) applied++; else refused++;
    }

    /* §snap-tsc — the guest TSC resumes from the value it had at save.
     *
     * ★This used to be skipped with the note «the engine rebases it» — and
     * nothing did.  Since §guest-tsc (35c8a818) the counter starts at 0 when
     * the VMM powers on, so after a load the guest saw the LOADING machine's
     * uptime: a counter that jumped backwards whenever that machine had been
     * up for less time than the saved one.  Measured 2026-10-31, Pandemonium
     * (Win98 cirrus koumei-dx8, guest TSC at save 0x1092049b33): its clock is
     * (rdtsc − start) / ticks_per_ms with a 64/32 `div`.  Loaded into a freshly
     * started VMM it dropped to the desktop within ~2 s with the display mode
     * left unrestored (loading over a session already in the game «worked»);
     * with the TSC restored it plays on.  gtsc_write is the guest's own WRMSR 0x10
     * path — it follows the pacer's G when that is on, and HV picks up the new
     * offset before its next entry. */
    if (h->tsc) gtsc_write(h->tsc);
    serial_printf("[SNAP] CPUX v%d: %d MSR applied, %d refused, tsc=%x, smm_base=%x in_smm=%d\n",
                  (UINT64)CPUX_VERSION, (UINT64)applied, (UINT64)refused, (UINT64)h->tsc,
                  (UINT64)h->smm_base, (UINT64)h->smm_in);
    return EFI_SUCCESS;
}

static snapshot_device_ops_t cpux_snap_ops = {
    .name        = "cpux",
    .magic       = 0x58555043U,   /* 'CPUX' */
    .version     = CPUX_VERSION,
    .size        = cpux_size,
    .fingerprint = NULL,
    .save        = cpux_save,
    .load        = cpux_load,
};

void cpux_snap_register(void) { snapshot_register(&cpux_snap_ops); }
