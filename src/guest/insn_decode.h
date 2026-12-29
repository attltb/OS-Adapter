#ifndef GUEST_INSN_DECODE_H
#define GUEST_INSN_DECODE_H

#include <efi.h>
#include "vm.h"

/*
 * insn_decode.h — narrow x86 instruction decoder for MMIO trap
 * dispatch (docs/device/DESIGN-MMIO-EMULATION.md, layer 2).
 *
 * Scope is the family that VGA / PAM trap regions actually receive:
 *
 *   mov  mem, reg / reg, mem / mem, imm
 *   movs / stos / lods (with optional REP prefix)
 *   and / or / xor mem, reg
 *   cmp  mem, reg / reg, mem   (reads mem, sets EFLAGS only)
 *
 * Anything outside this family decodes to X86_OP_UNSUPPORTED so the
 * caller can take the fatal-with-diagnostic path.  Prefixes covered:
 * REP / REPNE, segment override, operand-size (0x66), address-size
 * (0x67).  LOCK is decoded as a flag but not in the supported family.
 *
 * Defaults follow CR0.PE: real mode → 16-bit operand and address;
 * protected mode → 32-bit defaults (CS.D=1 assumed; 16-bit PMode is
 * outside our current boot path).
 */

typedef enum {
    X86_OP_UNSUPPORTED = 0,

    /* MOV — direction encoded in the enum so the caller does not
     * need to peek at modrm to know whether memory is the source or
     * destination of the access. */
    X86_OP_MOV_MEM_REG,    /* 0x88 / 0x89             — mem ← reg  */
    X86_OP_MOV_REG_MEM,    /* 0x8A / 0x8B             — reg ← mem  */
    X86_OP_MOV_MEM_IMM,    /* 0xC6 / 0xC7             — mem ← imm  */
    X86_OP_MOV_AX_MOFFS,   /* 0xA0 / 0xA1             — AX  ← [imm] */
    X86_OP_MOV_MOFFS_AX,   /* 0xA2 / 0xA3             — [imm] ← AX  */

    /* String ops — REP prefix is encoded separately in `rep`. */
    X86_OP_MOVS,           /* 0xA4 / 0xA5  ES:[DI] ← DS:[SI]       */
    X86_OP_STOS,           /* 0xAA / 0xAB  ES:[DI] ← AL/AX/EAX     */
    X86_OP_LODS,           /* 0xAC / 0xAD  AL/AX/EAX ← DS:[SI]     */

    /* ALU mem,reg — read-modify-write form used by planar raster ops. */
    X86_OP_AND_MEM_REG,    /* 0x20 / 0x21 */
    X86_OP_OR_MEM_REG,     /* 0x08 / 0x09 */
    X86_OP_XOR_MEM_REG,    /* 0x30 / 0x31 */

    /* CMP — reads memory, writes only EFLAGS (no memory write).  Used by
     * VGA-memory probe loops (DOS/4GW Doom: cmp [eax],dl / test / jz). */
    X86_OP_CMP_MEM_REG,    /* 0x38 / 0x39  flags ← mem - reg */
    X86_OP_CMP_REG_MEM,    /* 0x3A / 0x3B  flags ← reg - mem */
} x86_op_t;

typedef enum {
    X86_REP_NONE = 0,
    X86_REP_Z,             /* 0xF3 — REP / REPE / REPZ            */
    X86_REP_NZ,            /* 0xF2 — REPNE / REPNZ                */
} x86_rep_t;

typedef struct {
    x86_op_t  op;
    UINT8     op_size;        /* 1 / 2 / 4                       */
    UINT8     addr_size;      /* 2 / 4                           */
    UINT8     seg;            /* VM_SEG_DS by default; ES/CS/SS/FS/GS if overridden.
                               * For string ops the destination uses ES regardless. */
    x86_rep_t rep;
    UINT8     insn_len;       /* total prefix + opcode + modrm + sib + disp + imm bytes */

    /* Filled for MOV r/m,r ; MOV r,r/m ; ALU mem,reg — modrm.reg */
    UINT8     reg_idx;        /* 0..7 GPR index (AL/AX/EAX style by op_size) */

    /* Filled for MOV r/m, imm — sign/zero-extended to 32 bits */
    UINT32    imm;

    /* Filled for MOV mem ↔ moffs — the absolute offset within the
     * data segment. */
    UINT32    moffs;
} x86_decoded_t;

/*
 * Decode the instruction at `bytes`.  Caller fetches up to 15 bytes
 * via the usual mem_read8 helpers (CS_base + RIP).  Returns TRUE on
 * a fully decoded supported instruction; FALSE means out->op is
 * X86_OP_UNSUPPORTED and the caller should fatal with diagnostic
 * (out->insn_len may still be partial — useful for the diagnostic
 * dump but not for advancing RIP blindly).
 */
BOOLEAN x86_decode(const UINT8 *bytes, BOOLEAN cs_d_32, x86_decoded_t *out);

#endif /* GUEST_INSN_DECODE_H */
