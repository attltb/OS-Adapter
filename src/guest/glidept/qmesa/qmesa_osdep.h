/*
 * qmesa_osdep.h — what qemu-3dfx's Mesa host files took from QEMU ("qemu/osdep.h" · "qemu/atomic.h") — X2 Mesa GL PT.
 * The files in this folder are kjliew/qemu-3dfx 4776869 qemu-1/hw/mesa (GPL-2.0-or-later), changed only where marked «OSA».
 */
#ifndef QMESA_OSDEP_H
#define QMESA_OSDEP_H
#include "../q3dfx/q3dfx_osdep.h"
#include <stdbool.h>
#include <unistd.h>
#define g_new0(t, n) ((t *)calloc((n), sizeof(t)))
#define g_malloc0(n) calloc(1, (n))
#define qatomic_read(p)    __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define qatomic_set(p, v)  __atomic_store_n((p), (v), __ATOMIC_RELEASE)
static inline uintptr_t qmesa_page_size(void) { return (uintptr_t)sysconf(_SC_PAGESIZE); }
#define qemu_real_host_page_size() qmesa_page_size()
#define qemu_real_host_page_mask() (~(qmesa_page_size() - 1))
#endif
