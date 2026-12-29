/*
 * insn_decode.c — narrow x86 decoder for MMIO trap dispatch.
 *
 * See insn_decode.h for the supported family.  Implementation is a
 * single linear pass over the byte stream — prefix loop, opcode
 * dispatch, optional modrm + sib + disp, optional imm.  Anything
 * outside the family marks the instruction unsupported and bails
 * out as soon as it is recognized so the caller can fatal cleanly.
 */

#include "guest/insn_decode.h"

/* ---- prefix bytes -------------------------------------------------- */

#define PFX_LOCK        0xF0
#define PFX_REPNE       0xF2
#define PFX_REPE        0xF3
#define PFX_SEG_CS      0x2E
#define PFX_SEG_SS      0x36
#define PFX_SEG_DS      0x3E
#define PFX_SEG_ES      0x26
#define PFX_SEG_FS      0x64
#define PFX_SEG_GS      0x65
#define PFX_OP_SIZE     0x66
#define PFX_ADDR_SIZE   0x67

/* modrm + optional SIB + displacement length.  We never compute the
 * effective address (the trap delivers the GPA); only the byte count
 * matters so insn_len comes out right for RIP advancement. */
static UINT8 modrm_sib_disp_len(const UINT8 *p, BOOLEAN addr_32)
{
    UINT8 modrm = p[0];
    UINT8 mod = (modrm >> 6) & 0x3;
    UINT8 rm  = modrm & 0x7;
    UINT8 len = 1;  /* modrm itself */

    if (mod == 0x3) return len;

    if (addr_32) {
        BOOLEAN has_sib = (rm == 0x4);
        UINT8 sib_base = 0;
        if (has_sib) {
            sib_base = p[1] & 0x7;
            len += 1;
        }
        if (mod == 0x1) len += 1;
        else if (mod == 0x2) len += 4;
        else if (mod == 0x0) {
            if (has_sib && sib_base == 0x5) len += 4;
            else if (!has_sib && rm == 0x5)  len += 4;
        }
    } else {
        if (mod == 0x1) len += 1;
        else if (mod == 0x2) len += 2;
        else if (mod == 0x0 && rm == 0x6) len += 2;
    }
    return len;
}

/* ---- main decoder -------------------------------------------------- */

BOOLEAN x86_decode(const UINT8 *bytes, BOOLEAN cs_d_32, x86_decoded_t *out)
{
    *out = (x86_decoded_t){0};
    out->op_size   = cs_d_32 ? 4 : 2;
    out->addr_size = cs_d_32 ? 4 : 2;
    out->seg       = VM_SEG_DS;

    UINT32 i = 0;
    BOOLEAN locked = FALSE;

    /* Prefix loop — at most 4 of distinct kinds, but real code can
     * stack the same kind redundantly; cap at 4 iterations to avoid
     * pathological garbage running away. */
    for (int n = 0; n < 4; n++) {
        UINT8 b = bytes[i];
        switch (b) {
        case PFX_LOCK:      locked = TRUE; i++; continue;
        case PFX_REPE:      out->rep = X86_REP_Z;  i++; continue;
        case PFX_REPNE:     out->rep = X86_REP_NZ; i++; continue;
        case PFX_SEG_CS:    out->seg = VM_SEG_CS;  i++; continue;
        case PFX_SEG_SS:    out->seg = VM_SEG_SS;  i++; continue;
        case PFX_SEG_DS:    out->seg = VM_SEG_DS;  i++; continue;
        case PFX_SEG_ES:    out->seg = VM_SEG_ES;  i++; continue;
        case PFX_SEG_FS:    out->seg = VM_SEG_FS;  i++; continue;
        case PFX_SEG_GS:    out->seg = VM_SEG_GS;  i++; continue;
        case PFX_OP_SIZE:   out->op_size   = cs_d_32 ? 2 : 4; i++; continue;
        case PFX_ADDR_SIZE: out->addr_size = cs_d_32 ? 2 : 4; i++; continue;
        }
        break;
    }

    /* LOCK prefix is outside our supported family — every supported
     * opcode here is unlocked in real code paths.  Surface as
     * unsupported so the caller fatals with diagnostic. */
    if (locked) {
        out->insn_len = i;
        return FALSE;
    }

    UINT8 opcode = bytes[i++];
    UINT8 op_size = out->op_size;
    BOOLEAN op_w  = (opcode & 1);  /* 0 = byte, 1 = word/dword */

    switch (opcode) {

    /* ---- MOV r/m, r (0x88, 0x89) ---- */
    case 0x88: case 0x89: {
        UINT8 modrm = bytes[i];
        UINT8 mod   = (modrm >> 6) & 0x3;
        if (mod == 0x3) { out->op = X86_OP_UNSUPPORTED; out->insn_len = i; return FALSE; }
        out->reg_idx = (modrm >> 3) & 0x7;
        out->op_size = op_w ? op_size : 1;
        i += modrm_sib_disp_len(&bytes[i], out->addr_size == 4);
        out->op = X86_OP_MOV_MEM_REG;
        out->insn_len = i;
        return TRUE;
    }

    /* ---- MOV r, r/m (0x8A, 0x8B) ---- */
    case 0x8A: case 0x8B: {
        UINT8 modrm = bytes[i];
        UINT8 mod   = (modrm >> 6) & 0x3;
        if (mod == 0x3) { out->op = X86_OP_UNSUPPORTED; out->insn_len = i; return FALSE; }
        out->reg_idx = (modrm >> 3) & 0x7;
        out->op_size = op_w ? op_size : 1;
        i += modrm_sib_disp_len(&bytes[i], out->addr_size == 4);
        out->op = X86_OP_MOV_REG_MEM;
        out->insn_len = i;
        return TRUE;
    }

    /* ---- MOV r/m, imm (0xC6, 0xC7) ---- */
    case 0xC6: case 0xC7: {
        UINT8 modrm = bytes[i];
        UINT8 mod   = (modrm >> 6) & 0x3;
        UINT8 reg   = (modrm >> 3) & 0x7;
        if (mod == 0x3 || reg != 0) { out->op = X86_OP_UNSUPPORTED; out->insn_len = i; return FALSE; }
        out->op_size = op_w ? op_size : 1;
        i += modrm_sib_disp_len(&bytes[i], out->addr_size == 4);
        switch (out->op_size) {
        case 1: out->imm = bytes[i]; i += 1; break;
        case 2: out->imm = bytes[i] | (bytes[i+1] << 8); i += 2; break;
        case 4: out->imm = (UINT32)bytes[i] | ((UINT32)bytes[i+1] << 8)
                         | ((UINT32)bytes[i+2] << 16) | ((UINT32)bytes[i+3] << 24);
                i += 4; break;
        }
        out->op = X86_OP_MOV_MEM_IMM;
        out->insn_len = i;
        return TRUE;
    }

    /* ---- MOV AL/AX/EAX, moffs (0xA0, 0xA1) ---- */
    case 0xA0: case 0xA1: {
        out->op_size = op_w ? op_size : 1;
        if (out->addr_size == 2) {
            out->moffs = bytes[i] | (bytes[i+1] << 8); i += 2;
        } else {
            out->moffs = (UINT32)bytes[i] | ((UINT32)bytes[i+1] << 8)
                       | ((UINT32)bytes[i+2] << 16) | ((UINT32)bytes[i+3] << 24);
            i += 4;
        }
        out->op = X86_OP_MOV_AX_MOFFS;
        out->insn_len = i;
        return TRUE;
    }

    /* ---- MOV moffs, AL/AX/EAX (0xA2, 0xA3) ---- */
    case 0xA2: case 0xA3: {
        out->op_size = op_w ? op_size : 1;
        if (out->addr_size == 2) {
            out->moffs = bytes[i] | (bytes[i+1] << 8); i += 2;
        } else {
            out->moffs = (UINT32)bytes[i] | ((UINT32)bytes[i+1] << 8)
                       | ((UINT32)bytes[i+2] << 16) | ((UINT32)bytes[i+3] << 24);
            i += 4;
        }
        out->op = X86_OP_MOV_MOFFS_AX;
        out->insn_len = i;
        return TRUE;
    }

    /* ---- MOVS (0xA4, 0xA5) ---- */
    case 0xA4: case 0xA5:
        out->op_size = op_w ? op_size : 1;
        out->op = X86_OP_MOVS;
        out->insn_len = i;
        return TRUE;

    /* ---- STOS (0xAA, 0xAB) ---- */
    case 0xAA: case 0xAB:
        out->op_size = op_w ? op_size : 1;
        out->op = X86_OP_STOS;
        out->insn_len = i;
        return TRUE;

    /* ---- LODS (0xAC, 0xAD) ---- */
    case 0xAC: case 0xAD:
        out->op_size = op_w ? op_size : 1;
        out->op = X86_OP_LODS;
        out->insn_len = i;
        return TRUE;

    /* ---- AND r/m, r (0x20, 0x21) ---- */
    case 0x20: case 0x21: {
        UINT8 modrm = bytes[i];
        UINT8 mod   = (modrm >> 6) & 0x3;
        if (mod == 0x3) { out->op = X86_OP_UNSUPPORTED; out->insn_len = i; return FALSE; }
        out->reg_idx = (modrm >> 3) & 0x7;
        out->op_size = op_w ? op_size : 1;
        i += modrm_sib_disp_len(&bytes[i], out->addr_size == 4);
        out->op = X86_OP_AND_MEM_REG;
        out->insn_len = i;
        return TRUE;
    }

    /* ---- OR r/m, r (0x08, 0x09) ---- */
    case 0x08: case 0x09: {
        UINT8 modrm = bytes[i];
        UINT8 mod   = (modrm >> 6) & 0x3;
        if (mod == 0x3) { out->op = X86_OP_UNSUPPORTED; out->insn_len = i; return FALSE; }
        out->reg_idx = (modrm >> 3) & 0x7;
        out->op_size = op_w ? op_size : 1;
        i += modrm_sib_disp_len(&bytes[i], out->addr_size == 4);
        out->op = X86_OP_OR_MEM_REG;
        out->insn_len = i;
        return TRUE;
    }

    /* ---- XOR r/m, r (0x30, 0x31) ---- */
    case 0x30: case 0x31: {
        UINT8 modrm = bytes[i];
        UINT8 mod   = (modrm >> 6) & 0x3;
        if (mod == 0x3) { out->op = X86_OP_UNSUPPORTED; out->insn_len = i; return FALSE; }
        out->reg_idx = (modrm >> 3) & 0x7;
        out->op_size = op_w ? op_size : 1;
        i += modrm_sib_disp_len(&bytes[i], out->addr_size == 4);
        out->op = X86_OP_XOR_MEM_REG;
        out->insn_len = i;
        return TRUE;
    }

    /* ---- CMP r/m, r (0x38, 0x39) — flags ← mem - reg ---- */
    case 0x38: case 0x39: {
        UINT8 modrm = bytes[i];
        UINT8 mod   = (modrm >> 6) & 0x3;
        if (mod == 0x3) { out->op = X86_OP_UNSUPPORTED; out->insn_len = i; return FALSE; }
        out->reg_idx = (modrm >> 3) & 0x7;
        out->op_size = op_w ? op_size : 1;
        i += modrm_sib_disp_len(&bytes[i], out->addr_size == 4);
        out->op = X86_OP_CMP_MEM_REG;
        out->insn_len = i;
        return TRUE;
    }

    /* ---- CMP r, r/m (0x3A, 0x3B) — flags ← reg - mem ---- */
    case 0x3A: case 0x3B: {
        UINT8 modrm = bytes[i];
        UINT8 mod   = (modrm >> 6) & 0x3;
        if (mod == 0x3) { out->op = X86_OP_UNSUPPORTED; out->insn_len = i; return FALSE; }
        out->reg_idx = (modrm >> 3) & 0x7;
        out->op_size = op_w ? op_size : 1;
        i += modrm_sib_disp_len(&bytes[i], out->addr_size == 4);
        out->op = X86_OP_CMP_REG_MEM;
        out->insn_len = i;
        return TRUE;
    }

    default:
        out->op = X86_OP_UNSUPPORTED;
        out->insn_len = i;
        return FALSE;
    }
}
