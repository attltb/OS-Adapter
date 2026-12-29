#ifndef TOOLS_DISASM_H
#define TOOLS_DISASM_H

#include <efi.h>

/*
 * disasm.h — thin Zydis adapter for the Layer 3 Execution State app.
 *
 * Backend: Zydis v4.1.1 (third_party/zydis, MIT, vendored).  This module
 * wraps decode + Intel-format into a single call so callers don't pull
 * Zydis types into their headers.
 *
 * Scope is "show one instruction line": length + formatted text.  No
 * semantic analysis, no hooks, no operand inspection — those are
 * available through Zydis directly when needed later.
 */

typedef struct {
    UINT8  length;             /* total bytes consumed (0 if invalid) */
    char   text[80];           /* "MOV  AH, 02h" Intel syntax, NUL-terminated */
} disasm_result_t;

/* One-time backend init.  Internally idempotent (safe to call multiple
 * times — sets up the Zydis decoder + formatter singletons). */
void disasm_init(void);

/* Decode + format a single instruction.
 *
 *   bytes      pointer to the byte stream (caller-owned, ≥ avail bytes readable)
 *   avail      number of valid bytes at `bytes` (Zydis needs up to 15)
 *   cs_ip      runtime address used for relative-branch display
 *               ("JMP +0A" vs "JMP 029E:000F")
 *   cs_d_32    TRUE = 32-bit protected mode (CS.D=1 + CR0.PE=1)
 *               FALSE = 16-bit (real mode or 16-bit protected — same
 *               decoder behaviour for our display purposes).  64-bit
 *               long mode is out of scope (1990s era).
 *   out        result; on failure length=0, text="(bad)"
 *
 * Returns TRUE on success, FALSE if Zydis rejects the bytes (invalid
 * encoding or insufficient bytes).  On FALSE, out->length advances by
 * 1 and text is "(bad)" so the caller can step past the bad byte. */
BOOLEAN disasm_one(const UINT8 *bytes, UINTN avail,
                   UINT64 cs_ip, BOOLEAN cs_d_32,
                   disasm_result_t *out);

#endif /* TOOLS_DISASM_H */
