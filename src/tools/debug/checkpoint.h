#ifndef TOOLS_DEBUG_CHECKPOINT_H
#define TOOLS_DEBUG_CHECKPOINT_H

#include <efi.h>
#include "config.h"
#include "tools/serial.h"

/* ================================================================== */
/* checkpoint_break — guest-execution halt hook                        */
/*                                                                     */
/* Historically this entered an interactive COM2 byte-loop (the        */
/* QEMU-era `chk-cmd` channel) dispatched by chk_dispatch().  That      */
/* transport died with the Linux+KVM pivot; the byte-loop, the         */
/* dispatcher and its cmd_* handlers (checkpoint.c) were retired.       */
/* Interactive inspection now lives in the key-driven debug console     */
/* (Ctrl+Alt+B -> ui_enter_console, src/ui/ui_console.c).              */
/*                                                                     */
/* What survives is the bare halt hook, still called from:             */
/*   - the unified TESTCPU oracle / jit TEST-mode gap halt          */
/*     (markverify.c, jit handlers) — stop here on a coverage gap;  */
/*   - the env-knob arming point at the first guest BREAK              */
/*     (vmm_test.c checkpoint_break — KVM_TESTCPU_* / markverify).     */
/* In a normal headless/interactive run it returns immediately.        */
/* ================================================================== */

void __attribute__((noinline, noclone)) checkpoint_break(void);

/*
 * CHECKPOINT macro has moved to host_breakpoint.h.
 * Include that header for CHECKPOINT(src, local, name).
 */

#endif /* TOOLS_DEBUG_CHECKPOINT_H */
