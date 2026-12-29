/*
 * §kirq — owner switch for the 8259 pair + 8254 (see kirq.h).
 */
#include "guest/irq/kirq.h"
#include "tools/serial.h"

static volatile BOOLEAN g_kirq_kern;

BOOLEAN kirq_kernel(void) { return g_kirq_kern; }

void kirq_set_kernel(BOOLEAN on)
{
    if (!kvm_backend_kirq() || on == g_kirq_kern) return;
    if (on) {
        pic_kirq_export();                                     /* pic.c's own flag goes up under its lock — line changes go to the kernel from there */
        pit_kirq_export();
        g_kirq_kern = TRUE;
    } else {
        extern void kvm_backend_mp_wake(void);
        kvm_backend_mp_wake();                                 /* the kernel's HLT does not travel (as apic_bus.c) */
        pic_kirq_import();                                     /* PIC first — our counter 0 re-arms in pit_kirq_import and must find our 8259 */
        pit_kirq_import();
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        g_kirq_kern = FALSE;
    }
    static unsigned n; n++;
    if (n <= 6 || !(n & (n - 1))) {                            /* 처음 6 번 · 그 뒤 2 의 거듭제곱마다 (HYBRID 는 자주 넘긴다) */
        extern void pit_kirq_align_stats(UINT64 *waits, UINT64 *max_us, UINT64 *lost_us);
        UINT64 w, m, l; pit_kirq_align_stats(&w, &m, &l);
        serial_printf("[kirq] 8259 · 8254 주인 → %a (#%u) · §kirq-align 기다림 %u 번 (최대 %u µs) · 넘길 때 잃은 위상 합 %u µs\n",
                      on ? "KVM 커널 (HV)" : "우리 (JIT 또는 일시정지)", (UINT64)n, w, m, l);
    }
}
