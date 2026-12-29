/*
 * tools/debug/breakpoint.c -- One-shot breakpoints via x86 debug registers
 *
 * See breakpoint.h for design overview.
 *
 * DR7 encoding (per slot i = 0..3):
 *   Bit 2*i     : local enable for DRi
 *   Bits 16+4*i : condition  (00=exec, 01=write, 11=r/w)
 *   Bits 18+4*i : length     (00=1byte, 01=2byte, 11=4byte)
 *
 * DR6 status (per slot i = 0..3):
 *   Bit i : set when DRi triggered
 */

#include "config.h"

#if DEBUG_MODE >= 1

#include "tools/debug/breakpoint.h"
#include "tools/debug/checkpoint.h"
#include "vm.h"

extern vcpu_t *vcpu;

typedef struct {
    UINT64      gpa;
    unsigned    type;       /* BP_EXEC / BP_WRITE / BP_RW */
    const char *name;
    BOOLEAN     active;
} bp_slot_t;

static bp_slot_t slots[BP_MAX_SLOTS];

/* Host DR0-DR3 saved before loading guest breakpoints */
static UINT64 host_dr[4];
static UINT64 host_dr7;

/* ------------------------------------------------------------------ */
/* DR access helpers (inline asm)                                     */
/* ------------------------------------------------------------------ */

static inline UINT64 read_dr0(void) { UINT64 v; asm volatile("mov %%dr0,%0":"=r"(v)); return v; }
static inline UINT64 read_dr1(void) { UINT64 v; asm volatile("mov %%dr1,%0":"=r"(v)); return v; }
static inline UINT64 read_dr2(void) { UINT64 v; asm volatile("mov %%dr2,%0":"=r"(v)); return v; }
static inline UINT64 read_dr3(void) { UINT64 v; asm volatile("mov %%dr3,%0":"=r"(v)); return v; }
static inline UINT64 read_dr6(void) { UINT64 v; asm volatile("mov %%dr6,%0":"=r"(v)); return v; }
static inline UINT64 read_dr7(void) { UINT64 v; asm volatile("mov %%dr7,%0":"=r"(v)); return v; }

static inline void write_dr0(UINT64 v) { asm volatile("mov %0,%%dr0"::"r"(v)); }
static inline void write_dr1(UINT64 v) { asm volatile("mov %0,%%dr1"::"r"(v)); }
static inline void write_dr2(UINT64 v) { asm volatile("mov %0,%%dr2"::"r"(v)); }
static inline void write_dr3(UINT64 v) { asm volatile("mov %0,%%dr3"::"r"(v)); }
static inline void write_dr6(UINT64 v) { asm volatile("mov %0,%%dr6"::"r"(v)); }
static inline void write_dr7(UINT64 v) { asm volatile("mov %0,%%dr7"::"r"(v)); }

typedef void (*dr_write_fn)(UINT64);
static dr_write_fn dr_writers[] = { write_dr0, write_dr1, write_dr2, write_dr3 };

typedef UINT64 (*dr_read_fn)(void);
static dr_read_fn dr_readers[] = { read_dr0, read_dr1, read_dr2, read_dr3 };

/* ------------------------------------------------------------------ */
/* DR7 builder                                                        */
/* ------------------------------------------------------------------ */

static UINT64 build_dr7(void)
{
    UINT64 dr7 = (1ULL << 10);  /* bit 10: reserved, must be 1 */

    for (int i = 0; i < BP_MAX_SLOTS; i++) {
        if (!slots[i].active)
            continue;

        /* Local enable for DRi */
        dr7 |= (1ULL << (2 * i));

        /* Condition: bits [17:16] of the 4-bit field at position 16+4*i */
        UINT64 cond;
        if (slots[i].type & BP_EXEC)
            cond = 0;   /* 00 = break on execution */
        else if (slots[i].type & BP_RW)
            cond = 3;   /* 11 = break on data read or write */
        else
            cond = 1;   /* 01 = break on data write only */

        /* Length: 00 = 1 byte (sufficient for exec; fine for data too) */
        UINT64 len = 0;

        dr7 |= (cond << (16 + 4 * i));
        dr7 |= (len  << (18 + 4 * i));
    }

    return dr7;
}

/* ------------------------------------------------------------------ */
/* fire                                                               */
/* ------------------------------------------------------------------ */

static void fire_breakpoint(int idx)
{
    serial_printf("\n[BP] %s hit (DR%c) @ %x:%x GPA=%x\n",
                  slots[idx].name, '0' + idx,
                  (UINT64)vcpu_seg_sel(vcpu, VM_SEG_CS),
                  vcpu_rip(vcpu), slots[idx].gpa);
    serial_printf("[CHK] %s\n", slots[idx].name);

    checkpoint_break();

    /* One-shot: deactivate */
    slots[idx].active = FALSE;
}

/* ================================================================== */
/* Public API                                                         */
/* ================================================================== */

void bp_set(UINT64 gpa, unsigned type, const char *name)
{
    int slot = -1;
    for (int i = 0; i < BP_MAX_SLOTS; i++) {
        if (!slots[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        serial_print("[BP] ERROR: no free slot (max 4)\n");
        return;
    }

    slots[slot].gpa    = gpa;
    slots[slot].type   = type;
    slots[slot].name   = name;
    slots[slot].active = TRUE;

    serial_print("[BP] set ");
    serial_print(name);
    serial_print(" @ 0x");
    serial_print_hex(gpa);
    if (type & BP_EXEC)  serial_print(" X");
    if (type & BP_WRITE) serial_print(" W");
    if (type & BP_RW)    serial_print(" RW");
    serial_print(" -> DR");
    serial_putc('0' + slot);
    serial_print("\n");
}

void bp_clear(UINT64 gpa)
{
    for (int i = 0; i < BP_MAX_SLOTS; i++) {
        if (slots[i].active && slots[i].gpa == gpa) {
            slots[i].active = FALSE;
            return;
        }
    }
}

void bp_clear_all(void)
{
    for (int i = 0; i < BP_MAX_SLOTS; i++)
        slots[i].active = FALSE;
}

/* ================================================================== */
/* DR load/unload around VMRUN                                        */
/* ================================================================== */

void bp_load_dr(void)
{
    BOOLEAN any_active = FALSE;
    for (int i = 0; i < BP_MAX_SLOTS; i++)
        if (slots[i].active) { any_active = TRUE; break; }

    if (!any_active)
        return;

    /* Save host DRs */
    for (int i = 0; i < 4; i++)
        host_dr[i] = dr_readers[i]();
    host_dr7 = read_dr7();

    /* Load breakpoint addresses into DR0-DR3 */
    for (int i = 0; i < BP_MAX_SLOTS; i++) {
        if (slots[i].active)
            dr_writers[i](slots[i].gpa);
    }

    /* Build and set DR7 */
    UINT64 dr7 = build_dr7();
    vcpu_set_dr7(vcpu, dr7);

    /* Clear DR6 so we get a clean status after VMEXIT */
    vcpu_set_dr6(vcpu, 0xFFFF0FF0);

    {
        static UINT64 last_dr7 = 0;
        if (dr7 != last_dr7) {
            serial_print("[BP-DR] load: DR7=");
            serial_print_hex(dr7);
            for (int i = 0; i < BP_MAX_SLOTS; i++) {
                if (slots[i].active) {
                    serial_print(" DR");
                    serial_putc('0' + i);
                    serial_print("=");
                    serial_print_hex(slots[i].gpa);
                    if (slots[i].type & BP_EXEC) serial_print("/X");
                    if (slots[i].type & BP_WRITE) serial_print("/W");
                    if (slots[i].type & BP_RW) serial_print("/RW");
                }
            }
            serial_print("\n");
            last_dr7 = dr7;
        }
    }
}

void bp_unload_dr(void)
{
    BOOLEAN any_active = FALSE;
    for (int i = 0; i < BP_MAX_SLOTS; i++)
        if (slots[i].active) { any_active = TRUE; break; }

    if (!any_active)
        return;

    /* Restore host DRs */
    for (int i = 0; i < 4; i++)
        dr_writers[i](host_dr[i]);
    write_dr7(host_dr7);
}

/* ================================================================== */
/* #DB handler                                                        */
/* ================================================================== */

BOOLEAN bp_handle_db(void)
{
    UINT64 dr6 = vcpu_dr6(vcpu);

    for (int i = 0; i < BP_MAX_SLOTS; i++) {
        if (!(dr6 & (1ULL << i)))
            continue;
        if (!slots[i].active)
            continue;

        /* Set RF (Resume Flag) so the instruction doesn't re-trigger */
        vcpu_set_rflags(vcpu, vcpu_rflags(vcpu) | (1ULL << 16));

        /* Clear DR6 status bits */
        vcpu_set_dr6(vcpu, 0xFFFF0FF0);

        fire_breakpoint(i);
        return TRUE;
    }

    return FALSE;
}

#endif /* DEBUG_MODE >= 1 */
