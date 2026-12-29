/* tools/debug/codepatch_bp.c -- Code-patch breakpoints (OUT 0xE9,AL).  See .h. */

#include "config.h"

#if DEBUG_MODE >= 1

#include "tools/debug/codepatch_bp.h"
#include "tools/debug/checkpoint.h"
#include "tools/serial.h"
#include "guest/mmio.h"        /* guest_lin_to_phys */
#include "vm.h"
#include "guest/command.h"   /* dc_note_write — §smc-guard 장부 */

#define CPBP_MAX     8
#define CPBP_OUT_B0  0xE6      /* OUT imm8, AL */
#define CPBP_OUT_B1  0xE9      /* port 0xE9    */

typedef struct {
    BOOLEAN     armed;
    UINT32      lin;           /* guest linear addr of the patched instruction */
    UINT8       orig[2];       /* original bytes (saved before patch)          */
    const char *name;
} cpbp_slot_t;

static cpbp_slot_t g_cpbp[CPBP_MAX];
static BOOLEAN     g_cpbp_stop = TRUE;

void cpbp_set_stop_on_hit(BOOLEAN stop) { g_cpbp_stop = stop; }

BOOLEAN cpbp_armed_any(void)
{
    for (int i = 0; i < CPBP_MAX; i++)
        if (g_cpbp[i].armed) return TRUE;
    return FALSE;
}

/* Host byte pointer for a guest LINEAR address under the vcpu's current paging.
 * NULL if untranslatable or outside guest RAM. */
static UINT8 *cpbp_host_ptr(vcpu_t *v, UINT32 lin)
{
    UINT32 phys;
    if (!guest_lin_to_phys(v, lin, &phys)) return NULL;
    UINTN pfn = (UINTN)(phys >> GUEST_PAGE_SHIFT);
    if (pfn >= g_guest_num_pages || !guest_pages[pfn]) return NULL;
    return &guest_pages[pfn][phys & 0xFFFu];
}
/* 패치·복원도 게스트 RAM 쓰기다 — 그 바이트를 덮는 블록을 장부가 죽이게 알린다 (안 알리면 낡은 블록이 BP 를 못 본다). */
static void cpbp_note(vcpu_t *v, UINT32 lin)
{
    UINT32 phys;
    if (guest_lin_to_phys(v, lin, &phys)) dc_note_write(phys, 1u);
}

BOOLEAN cpbp_arm(vcpu_t *v, UINT32 lin, const char *name)
{
    /* Both patch bytes must be translatable (page straddle handled per-byte). */
    UINT8 *b0 = cpbp_host_ptr(v, lin);
    UINT8 *b1 = cpbp_host_ptr(v, lin + 1);
    if (!b0 || !b1) {
        serial_printf("[cpbp] arm FAIL @ %x (xlate)\n", (UINT64)lin);
        return FALSE;
    }
    int slot = -1;
    for (int i = 0; i < CPBP_MAX; i++)
        if (!g_cpbp[i].armed) { slot = i; break; }
    if (slot < 0) {
        serial_printf("[cpbp] arm FAIL @ %x (no slot)\n", (UINT64)lin);
        return FALSE;
    }
    g_cpbp[slot].armed   = TRUE;
    g_cpbp[slot].lin     = lin;
    g_cpbp[slot].orig[0] = *b0;
    g_cpbp[slot].orig[1] = *b1;
    g_cpbp[slot].name    = name;
    *b0 = CPBP_OUT_B0;
    *b1 = CPBP_OUT_B1;
    cpbp_note(v, lin); cpbp_note(v, lin + 1);
    serial_printf("[cpbp] arm @ %x (%a) orig=%02x %02x\n",
                  (UINT64)lin, name ? name : "",
                  (UINT64)g_cpbp[slot].orig[0], (UINT64)g_cpbp[slot].orig[1]);
    return TRUE;
}

static void cpbp_restore(vcpu_t *v, int i)
{
    UINT8 *b0 = cpbp_host_ptr(v, g_cpbp[i].lin);
    UINT8 *b1 = cpbp_host_ptr(v, g_cpbp[i].lin + 1);
    if (b0) *b0 = g_cpbp[i].orig[0];
    if (b1) *b1 = g_cpbp[i].orig[1];
    cpbp_note(v, g_cpbp[i].lin); cpbp_note(v, g_cpbp[i].lin + 1);
    g_cpbp[i].armed = FALSE;
}

void cpbp_disarm(vcpu_t *v, UINT32 lin)
{
    for (int i = 0; i < CPBP_MAX; i++)
        if (g_cpbp[i].armed && g_cpbp[i].lin == lin) cpbp_restore(v, i);
}

void cpbp_disarm_all(vcpu_t *v)
{
    for (int i = 0; i < CPBP_MAX; i++)
        if (g_cpbp[i].armed) cpbp_restore(v, i);
}

BOOLEAN cpbp_try_hit(vcpu_t *v)
{
    if (!cpbp_armed_any()) return FALSE;
    /* Current guest linear instruction address — RIP not yet advanced. */
    vm_seg_t cs  = vcpu_seg(v, VM_SEG_CS);
    UINT64   rip = vcpu_rip(v);
    UINT32   lin = (UINT32)(cs.base + (vm_seg_is_32bit(cs)
                              ? (rip & 0xFFFFFFFFu) : (rip & 0xFFFFu)));
    for (int i = 0; i < CPBP_MAX; i++) {
        if (g_cpbp[i].armed && g_cpbp[i].lin == lin) {
            const char *nm = g_cpbp[i].name;
            cpbp_restore(v, i);                /* original instruction back */
            serial_printf("[cpbp] HIT @ %x:%x lin=%x (%a)\n",
                          (UINT64)cs.selector, rip, (UINT64)lin, nm ? nm : "");
            if (g_cpbp_stop) checkpoint_break();
            return TRUE;   /* RIP left at patch → original insn re-executes */
        }
    }
    return FALSE;
}

#endif /* DEBUG_MODE >= 1 */
