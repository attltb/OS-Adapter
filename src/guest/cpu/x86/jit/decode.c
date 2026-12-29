/*
 * decode.c — instruction decoder front-end.  The custom fast path (prefix loop +
 * opcode dispatch via g_optab, modrm/imm parsing, operand lowering) plus the
 * Zydis fallback (zydis_to_idec), behind the sole jit_decode entry.  Produces
 * idec_t for the JIT translator.
 *
 * Exposes the front-end primitives the JIT translator re-uses at emit time
 * (read_imm / set_*_lop / decode_modrm / lower_operands / mn_is_x87 / jit_decode)
 * + jit_decode; consumes only the shared vocab via jit_internal.h.
 */
#include "guest/cpu/x86/jit/jit_internal.h"  /* vocab + idec_t + the decode decls */
#include <string.h>

/* The full x87 mnemonic set (incl. the control group and FWAIT) — routed to
 * ih_x87, the host-FPU-delegation engine.  FXSAVE/FXRSTOR are NOT here: they
 * are SSE-era host-state instructions, out of the x87 engine's scope. */
BOOLEAN mn_is_x87(UINT16 mn)
{
    switch (mn) {
    case ZYDIS_MNEMONIC_F2XM1:   case ZYDIS_MNEMONIC_FABS:
    case ZYDIS_MNEMONIC_FADD:    case ZYDIS_MNEMONIC_FADDP:
    case ZYDIS_MNEMONIC_FBLD:    case ZYDIS_MNEMONIC_FBSTP:
    case ZYDIS_MNEMONIC_FCHS:
    case ZYDIS_MNEMONIC_FCMOVB:  case ZYDIS_MNEMONIC_FCMOVBE:
    case ZYDIS_MNEMONIC_FCMOVE:  case ZYDIS_MNEMONIC_FCMOVNB:
    case ZYDIS_MNEMONIC_FCMOVNBE:case ZYDIS_MNEMONIC_FCMOVNE:
    case ZYDIS_MNEMONIC_FCMOVNU: case ZYDIS_MNEMONIC_FCMOVU:
    case ZYDIS_MNEMONIC_FCOM:    case ZYDIS_MNEMONIC_FCOMI:
    case ZYDIS_MNEMONIC_FCOMIP:  case ZYDIS_MNEMONIC_FCOMP:
    case ZYDIS_MNEMONIC_FCOMPP:  case ZYDIS_MNEMONIC_FCOS:
    case ZYDIS_MNEMONIC_FDECSTP: case ZYDIS_MNEMONIC_FDISI8087_NOP:
    case ZYDIS_MNEMONIC_FDIV:    case ZYDIS_MNEMONIC_FDIVP:
    case ZYDIS_MNEMONIC_FDIVR:   case ZYDIS_MNEMONIC_FDIVRP:
    case ZYDIS_MNEMONIC_FENI8087_NOP:case ZYDIS_MNEMONIC_FFREE:
    case ZYDIS_MNEMONIC_FFREEP:  case ZYDIS_MNEMONIC_FIADD:
    case ZYDIS_MNEMONIC_FICOM:   case ZYDIS_MNEMONIC_FICOMP:
    case ZYDIS_MNEMONIC_FIDIV:   case ZYDIS_MNEMONIC_FIDIVR:
    case ZYDIS_MNEMONIC_FILD:    case ZYDIS_MNEMONIC_FIMUL:
    case ZYDIS_MNEMONIC_FINCSTP: case ZYDIS_MNEMONIC_FIST:
    case ZYDIS_MNEMONIC_FISTP:   case ZYDIS_MNEMONIC_FISTTP:
    case ZYDIS_MNEMONIC_FISUB:   case ZYDIS_MNEMONIC_FISUBR:
    case ZYDIS_MNEMONIC_FLD:     case ZYDIS_MNEMONIC_FLD1:
    case ZYDIS_MNEMONIC_FLDCW:   case ZYDIS_MNEMONIC_FLDENV:
    case ZYDIS_MNEMONIC_FLDL2E:  case ZYDIS_MNEMONIC_FLDL2T:
    case ZYDIS_MNEMONIC_FLDLG2:  case ZYDIS_MNEMONIC_FLDLN2:
    case ZYDIS_MNEMONIC_FLDPI:   case ZYDIS_MNEMONIC_FLDZ:
    case ZYDIS_MNEMONIC_FMUL:    case ZYDIS_MNEMONIC_FMULP:
    case ZYDIS_MNEMONIC_FNCLEX:  case ZYDIS_MNEMONIC_FNINIT:
    case ZYDIS_MNEMONIC_FNOP:    case ZYDIS_MNEMONIC_FNSAVE:
    case ZYDIS_MNEMONIC_FNSTCW:  case ZYDIS_MNEMONIC_FNSTENV:
    case ZYDIS_MNEMONIC_FNSTSW:  case ZYDIS_MNEMONIC_FPATAN:
    case ZYDIS_MNEMONIC_FPREM:   case ZYDIS_MNEMONIC_FPREM1:
    case ZYDIS_MNEMONIC_FPTAN:   case ZYDIS_MNEMONIC_FRNDINT:
    case ZYDIS_MNEMONIC_FRSTOR:  case ZYDIS_MNEMONIC_FSCALE:
    case ZYDIS_MNEMONIC_FSETPM287_NOP:
    case ZYDIS_MNEMONIC_FSIN:    case ZYDIS_MNEMONIC_FSINCOS:
    case ZYDIS_MNEMONIC_FSQRT:   case ZYDIS_MNEMONIC_FST:
    case ZYDIS_MNEMONIC_FSTP:    case ZYDIS_MNEMONIC_FSTPNCE:
    case ZYDIS_MNEMONIC_FSUB:    case ZYDIS_MNEMONIC_FSUBP:
    case ZYDIS_MNEMONIC_FSUBR:   case ZYDIS_MNEMONIC_FSUBRP:
    case ZYDIS_MNEMONIC_FTST:    case ZYDIS_MNEMONIC_FUCOM:
    case ZYDIS_MNEMONIC_FUCOMI:  case ZYDIS_MNEMONIC_FUCOMIP:
    case ZYDIS_MNEMONIC_FUCOMP:  case ZYDIS_MNEMONIC_FUCOMPP:
    case ZYDIS_MNEMONIC_FWAIT:   case ZYDIS_MNEMONIC_FXAM:
    case ZYDIS_MNEMONIC_FXCH:    case ZYDIS_MNEMONIC_FXTRACT:
    case ZYDIS_MNEMONIC_FYL2X:   case ZYDIS_MNEMONIC_FYL2XP1:
        return TRUE;
    default:
        return FALSE;
    }
}

/* The MMX mnemonic set the delegation engine handles (the baseline MMX ISA:
 * P-arith/logic/compare/shift/mul/unpack/pack + MOVQ + EMMS).  These
 * mnemonics are shared with the 66/F2/F3-prefixed SSE2 XMM forms — the
 * engine keys on the recorded mandatory prefix to pick the MMX vs SSE leg.
 * MOVD (GPR operand) and PSHUFW/MOVNTQ/PMOVMSKB are not routed yet. */
BOOLEAN mn_is_mmx(UINT16 mn)
{
    switch (mn) {
    case ZYDIS_MNEMONIC_PADDB:    case ZYDIS_MNEMONIC_PADDW:
    case ZYDIS_MNEMONIC_PADDD:    case ZYDIS_MNEMONIC_PADDSB:
    case ZYDIS_MNEMONIC_PADDSW:   case ZYDIS_MNEMONIC_PADDUSB:
    case ZYDIS_MNEMONIC_PADDUSW:  case ZYDIS_MNEMONIC_PSUBB:
    case ZYDIS_MNEMONIC_PSUBW:    case ZYDIS_MNEMONIC_PSUBD:
    case ZYDIS_MNEMONIC_PSUBSB:   case ZYDIS_MNEMONIC_PSUBSW:
    case ZYDIS_MNEMONIC_PSUBUSB:  case ZYDIS_MNEMONIC_PSUBUSW:
    case ZYDIS_MNEMONIC_PAND:     case ZYDIS_MNEMONIC_PANDN:
    case ZYDIS_MNEMONIC_POR:      case ZYDIS_MNEMONIC_PXOR:
    case ZYDIS_MNEMONIC_PCMPEQB:  case ZYDIS_MNEMONIC_PCMPEQW:
    case ZYDIS_MNEMONIC_PCMPEQD:  case ZYDIS_MNEMONIC_PCMPGTB:
    case ZYDIS_MNEMONIC_PCMPGTW:  case ZYDIS_MNEMONIC_PCMPGTD:
    case ZYDIS_MNEMONIC_PSLLW:    case ZYDIS_MNEMONIC_PSLLD:
    case ZYDIS_MNEMONIC_PSLLQ:    case ZYDIS_MNEMONIC_PSRLW:
    case ZYDIS_MNEMONIC_PSRLD:    case ZYDIS_MNEMONIC_PSRLQ:
    case ZYDIS_MNEMONIC_PSRAW:    case ZYDIS_MNEMONIC_PSRAD:
    case ZYDIS_MNEMONIC_PMULLW:   case ZYDIS_MNEMONIC_PMULHW:
    case ZYDIS_MNEMONIC_PMADDWD:  case ZYDIS_MNEMONIC_PUNPCKLBW:
    case ZYDIS_MNEMONIC_PUNPCKLWD:case ZYDIS_MNEMONIC_PUNPCKLDQ:
    case ZYDIS_MNEMONIC_PUNPCKHBW:case ZYDIS_MNEMONIC_PUNPCKHWD:
    case ZYDIS_MNEMONIC_PUNPCKHDQ:case ZYDIS_MNEMONIC_PACKSSWB:
    case ZYDIS_MNEMONIC_PACKUSWB: case ZYDIS_MNEMONIC_PACKSSDW:
    case ZYDIS_MNEMONIC_MOVQ:     case ZYDIS_MNEMONIC_EMMS:
        return TRUE;
    default:
        return FALSE;
    }
}

/* The SSE/SSE2 mnemonic set the delegation engine handles (XMM packed/scalar
 * float arith/logic/compare/shuffle/convert, the SSE2 integer extensions, the
 * unaligned/aligned moves, FXSAVE).  GPR-operand forms (CVT*2SI, MOVMSK*,
 * COMISS/UCOMISS EFLAGS writers) and the streaming/state ops (MOVNT*,
 * LDMXCSR/STMXCSR, FXRSTOR) are not routed yet — VM fallback. */
BOOLEAN mn_is_sse(UINT16 mn)
{
    switch (mn) {
    case ZYDIS_MNEMONIC_ADDPS:    case ZYDIS_MNEMONIC_ADDPD:
    case ZYDIS_MNEMONIC_ADDSS:    case ZYDIS_MNEMONIC_ADDSD:
    case ZYDIS_MNEMONIC_SUBPS:    case ZYDIS_MNEMONIC_SUBPD:
    case ZYDIS_MNEMONIC_SUBSS:    case ZYDIS_MNEMONIC_SUBSD:
    case ZYDIS_MNEMONIC_MULPS:    case ZYDIS_MNEMONIC_MULPD:
    case ZYDIS_MNEMONIC_MULSS:    case ZYDIS_MNEMONIC_MULSD:
    case ZYDIS_MNEMONIC_DIVPS:    case ZYDIS_MNEMONIC_DIVPD:
    case ZYDIS_MNEMONIC_DIVSS:    case ZYDIS_MNEMONIC_DIVSD:
    case ZYDIS_MNEMONIC_MINPS:    case ZYDIS_MNEMONIC_MINPD:
    case ZYDIS_MNEMONIC_MINSS:    case ZYDIS_MNEMONIC_MINSD:
    case ZYDIS_MNEMONIC_MAXPS:    case ZYDIS_MNEMONIC_MAXPD:
    case ZYDIS_MNEMONIC_MAXSS:    case ZYDIS_MNEMONIC_MAXSD:
    case ZYDIS_MNEMONIC_SQRTPS:   case ZYDIS_MNEMONIC_SQRTPD:
    case ZYDIS_MNEMONIC_SQRTSS:   case ZYDIS_MNEMONIC_SQRTSD:
    case ZYDIS_MNEMONIC_RCPPS:    case ZYDIS_MNEMONIC_RCPSS:
    case ZYDIS_MNEMONIC_RSQRTPS:  case ZYDIS_MNEMONIC_RSQRTSS:
    case ZYDIS_MNEMONIC_ANDPS:    case ZYDIS_MNEMONIC_ANDPD:
    case ZYDIS_MNEMONIC_ANDNPS:   case ZYDIS_MNEMONIC_ANDNPD:
    case ZYDIS_MNEMONIC_ORPS:     case ZYDIS_MNEMONIC_ORPD:
    case ZYDIS_MNEMONIC_XORPS:    case ZYDIS_MNEMONIC_XORPD:
    case ZYDIS_MNEMONIC_UNPCKLPS: case ZYDIS_MNEMONIC_UNPCKLPD:
    case ZYDIS_MNEMONIC_UNPCKHPS: case ZYDIS_MNEMONIC_UNPCKHPD:
    case ZYDIS_MNEMONIC_SHUFPS:   case ZYDIS_MNEMONIC_SHUFPD:
    case ZYDIS_MNEMONIC_CMPPS:    case ZYDIS_MNEMONIC_CMPPD:
    case ZYDIS_MNEMONIC_CMPSS:    case ZYDIS_MNEMONIC_CMPSD:  /* string form shape-gated at routing */
    case ZYDIS_MNEMONIC_MOVAPS:   case ZYDIS_MNEMONIC_MOVAPD:
    case ZYDIS_MNEMONIC_MOVUPS:   case ZYDIS_MNEMONIC_MOVUPD:
    case ZYDIS_MNEMONIC_CVTDQ2PS: case ZYDIS_MNEMONIC_CVTPS2DQ:
    case ZYDIS_MNEMONIC_CVTTPS2DQ:case ZYDIS_MNEMONIC_CVTPD2DQ:
    case ZYDIS_MNEMONIC_CVTTPD2DQ:case ZYDIS_MNEMONIC_CVTPD2PS:
    case ZYDIS_MNEMONIC_CVTPS2PD: case ZYDIS_MNEMONIC_CVTSD2SS:
    case ZYDIS_MNEMONIC_CVTSS2SD:
    case ZYDIS_MNEMONIC_PSHUFD:   case ZYDIS_MNEMONIC_PSHUFHW:
    case ZYDIS_MNEMONIC_PSHUFLW:
    case ZYDIS_MNEMONIC_PUNPCKLQDQ: case ZYDIS_MNEMONIC_PUNPCKHQDQ:
    case ZYDIS_MNEMONIC_PADDQ:    case ZYDIS_MNEMONIC_PSUBQ:
    case ZYDIS_MNEMONIC_PAVGB:    case ZYDIS_MNEMONIC_PAVGW:
    case ZYDIS_MNEMONIC_PMAXSW:   case ZYDIS_MNEMONIC_PMAXUB:
    case ZYDIS_MNEMONIC_PMINSW:   case ZYDIS_MNEMONIC_PMINUB:
    case ZYDIS_MNEMONIC_PMULHUW:  case ZYDIS_MNEMONIC_PMULUDQ:
    case ZYDIS_MNEMONIC_PSADBW:
    case ZYDIS_MNEMONIC_FXSAVE:
        return TRUE;
    default:
        return FALSE;
    }
}


/* 디코더의 «자리 판정» (iop_t) — Zydis 피연산자에서 종류·계급·색인·폭만 내린다. */
static void lower_iops(const ZydisDecodedInstruction *insn,
                       const ZydisDecodedOperand *ops, iop_t *io)
{
    for (int i = 0; i < LOP_MAX; i++) {
        iop_t *L = &io[i];
        L->kind = LOP_NONE; L->rk = RK_NONE; L->slot = 0; L->width = 0;
        if (i >= insn->operand_count) continue;
        const ZydisDecodedOperand *op = &ops[i];
        UINT32 w = op->size / 8u;
        L->width = (UINT8)w;
        switch (op->type) {
        case ZYDIS_OPERAND_TYPE_IMMEDIATE: L->kind = LOP_IMM; break;
        case ZYDIS_OPERAND_TYPE_REGISTER: {
            ZydisRegisterClass cls = ZydisRegisterGetClass(op->reg.value);
            ZyanI8 id = ZydisRegisterGetId(op->reg.value);
            if (cls == ZYDIS_REGCLASS_GPR8 && id >= 0 && id <= 7) {
                if (id < 4) { L->rk = RK_GPR8L; L->slot = (UINT8)id; }
                else        { L->rk = RK_GPR8H; L->slot = (UINT8)(id - 4); }
                L->kind = LOP_REG;
            } else if (cls == ZYDIS_REGCLASS_GPR16 && id >= 0 && id <= 7) {
                L->rk = RK_GPR16; L->slot = (UINT8)id; L->kind = LOP_REG;
            } else if (cls == ZYDIS_REGCLASS_GPR32 && id >= 0 && id <= 7) {
                L->rk = RK_GPR32; L->slot = (UINT8)id; L->kind = LOP_REG;
            } else if (cls == ZYDIS_REGCLASS_SEGMENT) {
                int sg = seg_index_from_zydis(op->reg.value);
                if (sg >= 0) { L->rk = RK_SEG; L->slot = (UINT8)sg; L->kind = LOP_REG; }
                else L->kind = LOP_RAW;
            } else if (cls == ZYDIS_REGCLASS_CONTROL && id >= 0 && id <= 7) {
                L->slot = (UINT8)id; L->kind = LOP_CREG;
            } else if (cls == ZYDIS_REGCLASS_DEBUG && id >= 0 && id <= 7) {
                L->slot = (UINT8)id; L->kind = LOP_DREG;
            } else L->kind = LOP_RAW;
            break;
        }
        case ZYDIS_OPERAND_TYPE_MEMORY:
            L->kind = (seg_index_from_zydis(op->mem.segment) >= 0) ? LOP_MEM : LOP_RAW;
            break;
        case ZYDIS_OPERAND_TYPE_POINTER: L->kind = LOP_FARPTR; break;
        default: L->kind = LOP_RAW; break;
        }
    }
}

/* Zydis front-end: fill the backend-neutral idec_t from a Zydis decode (this is
 * the only place the cache-miss path now touches Zydis structs; the lean custom
 * decoder will provide an alternate front-end producing the same idec_t). */
void zydis_to_idec(const ZydisDecodedInstruction *insn,
                          const ZydisDecodedOperand *ops, UINT8 mode, idec_t *d)
{
    d->mnemonic   = (UINT16)insn->mnemonic;
    d->ilen       = (UINT8)insn->length;
    d->opw        = (UINT8)(insn->operand_width / 8);
    d->addr32     = (insn->address_width == 32) ? 1 : 0;
    d->rep        = (insn->attributes & ZYDIS_ATTRIB_HAS_REPE)  ? 2u
                  : (insn->attributes & ZYDIS_ATTRIB_HAS_REPNE) ? 3u
                  : (insn->attributes & ZYDIS_ATTRIB_HAS_REP)   ? 1u : 0u;
    d->mode       = mode;
    d->opcount    = (UINT8)insn->operand_count_visible;
    d->branch_far = (insn->meta.branch_type == ZYDIS_BRANCH_TYPE_FAR) ? 1 : 0;
    lower_iops(insn, ops, d->op);
    /* ★R3 ⓙ — mandatory prefix: raw 접두사 중 66/F2/F3 (F2/F3 우선).  MMX/SSE 이외에선 안 읽힌다. */
    d->mpfx = 0u;
    {   ZyanU8 q;
        for (q = 0; q < insn->raw.prefix_count; q++) {
            ZyanU8 v = insn->raw.prefixes[q].value;
            if (v == 0xF2u || v == 0xF3u) d->mpfx = v;
            else if (v == 0x66u && d->mpfx == 0u) d->mpfx = v;
        }
    }
}

/* ---- lean decode tables -------------------------------------------------------
 * Raw instruction bytes → idec_t with NO Zydis (the ~15-20× win).  These tables
 * (g_optab below) and the shared helpers (decode_modrm/read_imm/set_reg_lop) are
 * the body of jit_decode()'s custom fast front-end; an unhandled opcode/shape
 * jumps to jit_decode's Zydis fallback.  Validated by the testcpu HV oracle.
 * Zydis-only: REP-prefixed strings, far-ptr loads (LDS/LES/LFS/LGS), far CALL/JMP,
 * the rest of the 0F map. */

enum { XD_NOOPND = 1u << 0,   /* no explicit operands (opcount 0)               */
       XD_OSZMN  = 1u << 1,   /* mnemonic is the .D variant when op-size is 32  */
       XD_FAR    = 1u << 2 }; /* far transfer (branch_far = 1)                  */
typedef struct { UINT16 mn16, mn32; UINT8 flags; } opdesc_t;

/* mn16==ZYDIS_MNEMONIC_INVALID(0) → opcode not yet handled (default-init). */
static const opdesc_t g_optab[256] = {
    [0x90] = { ZYDIS_MNEMONIC_NOP,   ZYDIS_MNEMONIC_NOP,    XD_NOOPND },
    [0xF8] = { ZYDIS_MNEMONIC_CLC,   ZYDIS_MNEMONIC_CLC,    XD_NOOPND },
    [0xF9] = { ZYDIS_MNEMONIC_STC,   ZYDIS_MNEMONIC_STC,    XD_NOOPND },
    [0xF5] = { ZYDIS_MNEMONIC_CMC,   ZYDIS_MNEMONIC_CMC,    XD_NOOPND },
    [0xFC] = { ZYDIS_MNEMONIC_CLD,   ZYDIS_MNEMONIC_CLD,    XD_NOOPND },
    [0xFD] = { ZYDIS_MNEMONIC_STD,   ZYDIS_MNEMONIC_STD,    XD_NOOPND },
    [0xFA] = { ZYDIS_MNEMONIC_CLI,   ZYDIS_MNEMONIC_CLI,    XD_NOOPND },
    [0xFB] = { ZYDIS_MNEMONIC_STI,   ZYDIS_MNEMONIC_STI,    XD_NOOPND },
    [0xF4] = { ZYDIS_MNEMONIC_HLT,   ZYDIS_MNEMONIC_HLT,    XD_NOOPND },
    [0xC9] = { ZYDIS_MNEMONIC_LEAVE, ZYDIS_MNEMONIC_LEAVE,  XD_NOOPND },
    [0xC3] = { ZYDIS_MNEMONIC_RET,   ZYDIS_MNEMONIC_RET,    XD_NOOPND },
    [0xCC] = { ZYDIS_MNEMONIC_INT3,  ZYDIS_MNEMONIC_INT3,   XD_NOOPND },
    [0xCE] = { ZYDIS_MNEMONIC_INTO,  ZYDIS_MNEMONIC_INTO,   XD_NOOPND },
    [0x98] = { ZYDIS_MNEMONIC_CBW,   ZYDIS_MNEMONIC_CWDE,   XD_NOOPND | XD_OSZMN },
    [0x99] = { ZYDIS_MNEMONIC_CWD,   ZYDIS_MNEMONIC_CDQ,    XD_NOOPND | XD_OSZMN },
    [0x60] = { ZYDIS_MNEMONIC_PUSHA, ZYDIS_MNEMONIC_PUSHAD, XD_NOOPND | XD_OSZMN },
    [0x61] = { ZYDIS_MNEMONIC_POPA,  ZYDIS_MNEMONIC_POPAD,  XD_NOOPND | XD_OSZMN },
    [0x9C] = { ZYDIS_MNEMONIC_PUSHF, ZYDIS_MNEMONIC_PUSHFD, XD_NOOPND | XD_OSZMN },
    [0x9D] = { ZYDIS_MNEMONIC_POPF,  ZYDIS_MNEMONIC_POPFD,  XD_NOOPND | XD_OSZMN },
    [0xCF] = { ZYDIS_MNEMONIC_IRET,  ZYDIS_MNEMONIC_IRETD,  XD_NOOPND | XD_OSZMN },
};

/* Read `n` immediate bytes (n≤4) little-endian at ib[*pp] and sign-extend to u64
 * — matches Zydis imm.value.u for the signed ALU/MOV/branch immediates, and the
 * handlers cast L->imm to INT64 directly (branch rel, PUSH imm8) so the extension
 * is load-bearing, not just for verification.  Advances *pp; FALSE past 15. */
/* §imm-patch — 상수 필드 기록기 (jit_internal.h 의 설명).  같은 자리를 두 번 읽어도
 * 한 줄이다 — 번역기가 한 명령을 여러 셰이프로 시도하면서 같은 오프셋을 다시 읽는다. */
jcf_t g_jcf[JCF_MAX];
UINT8 g_jcf_n;
void jcf_note(UINT8 off, UINT8 width, UINT8 kind, UINT32 raw)
{
    for (UINT8 i = 0; i < g_jcf_n; i++)
        if (g_jcf[i].off == off && g_jcf[i].width == width && g_jcf[i].kind == kind) return;
    if (g_jcf_n >= JCF_MAX) { g_jcf_n = 0xFF; return; }   /* ★넘침 = «모른다» — 소비자가 표를 안 만든다 */
    g_jcf[g_jcf_n].off = off; g_jcf[g_jcf_n].width = width; g_jcf[g_jcf_n].kind = kind; g_jcf[g_jcf_n].raw = raw;
    g_jcf_n++;
}

BOOLEAN read_imm(const UINT8 *ib, UINT32 *pp, UINT8 n, UINT64 *out)
{
    if (*pp + n > 15) return FALSE;
    UINT64 v = 0;
    for (UINT8 i = 0; i < n; i++) v |= (UINT64)ib[*pp + i] << (8u * i);
    if (g_jcf_n != 0xFF) jcf_note((UINT8)*pp, n, JCF_IMM, (UINT32)v);
    *pp += n;
    UINT64 sbit = 1ull << (8u * n - 1);          /* n≤4 → no shift overflow */
    if (v & sbit) v |= ~((sbit << 1) - 1u);      /* sign-extend bits [8n..63] */
    *out = v; return TRUE;
}

/* Zero-extending immediate reader — for the unsigned imm8 fields (I/O port,
 * INT vector) where Zydis leaves imm.value.u zero-extended. */
BOOLEAN read_imm_zx(const UINT8 *ib, UINT32 *pp, UINT8 n, UINT64 *out)
{
    if (*pp + n > 15) return FALSE;
    UINT64 v = 0;
    for (UINT8 i = 0; i < n; i++) v |= (UINT64)ib[*pp + i] << (8u * i);
    if (g_jcf_n != 0xFF) jcf_note((UINT8)*pp, n, JCF_IMM, (UINT32)v);
    *pp += n; *out = v; return TRUE;
}

/* Core ModRM (+SIB+disp) decode at ib[*pp]: fill `rm` (memory or register,
 * `width` bytes) and output the raw reg-field digit (*regf — a register slot for
 * r/m,reg shapes, an opcode-extension /digit for group ops).  Advance *pp.
 * addr32 = 32-bit addressing; seg_ovr = override segment (VM_SEG_*) or -1.
 * BP/EBP/ESP → SS 기본 세그먼트를 포함한다.
 * Returns FALSE if the bytes run past the 15-byte window.
 * ★디코드의 «판단» 만 낸다 — 렌더링이 아니다 (G2).  `scale` 이 아니라 **`shift`** 를
 *   낸다 — 그릇(`shift_amt`)이 로그를 싣는다. */
/* ★§modrm-table — ModRM · SIB 의 규칙 한 벌 (jit_internal.h 의 `decode_modrm_raw` 가 짚는다).  기동 때 한 번 채운다. */
UINT16 g_dmrm[2][32];
__attribute__((constructor)) static void dmrm_build(void)
{
    for (UINT32 a = 0; a < 2u; a++)
        for (UINT32 mr = 0; mr < 32u; mr++) {
            const UINT8 mod = (UINT8)(mr >> 3), rmf = (UINT8)(mr & 7u);
            UINT32 base = 15u, index = 15u, ss = 0u, dispsz = 0u, sib = 0u;   /* 15 = 없음 */
            if (mod == 3u) { g_dmrm[a][mr] = (UINT16)DMRM_REG; continue; }
            if (a) {
                dispsz = (mod == 1u) ? 1u : (mod == 2u) ? 4u : 0u;
                if (rmf == 4u) sib = 1u;                                             /* base · index · seg 는 SIB 가 */
                else if (rmf == 5u && mod == 0u) dispsz = 4u;                        /* [disp32] */
                else { base = rmf; ss = (rmf == 5u); }
            } else {                                                                 /* 16 비트 주소 */
                dispsz = (mod == 1u) ? 1u : (mod == 2u) ? 2u : 0u;
                switch (rmf) {
                case 0: base = 3; index = 6; break;                                  /* [BX+SI] */
                case 1: base = 3; index = 7; break;                                  /* [BX+DI] */
                case 2: base = 5; index = 6; ss = 1u; break;                         /* [BP+SI] */
                case 3: base = 5; index = 7; ss = 1u; break;                         /* [BP+DI] */
                case 4: base = 6; break;                                             /* [SI] */
                case 5: base = 7; break;                                             /* [DI] */
                case 6: if (mod == 0u) dispsz = 2u;                                  /* [disp16] */
                        else { base = 5; ss = 1u; }                                  /* [BP+disp] */
                        break;
                default: base = 3; break;                                            /* 7: [BX] */
                }
            }
            g_dmrm[a][mr] = (UINT16)(base | index << 4 | (ss ? DMRM_SS : 0u) | ((dispsz == 4u) ? 3u : dispsz) << 9 | (sib ? DMRM_SIB : 0u));
        }
}
/* Decode one instruction into an idec_t for the JIT delegation path — the SOLE decode
 * entry (the former fused_decode_arm / jit_decode / jit_decode_full three layers are
 * collapsed here).  The custom fast front-end (prefix loop + opcode dispatch) fills
 * *dec for the ported shapes and returns TRUE; any unported shape (far-ptr loads, rest
 * of 0F, REP/SSE mandatory-prefix forms, …) jumps to the Zydis fallback at the tail.
 * FALSE only if even Zydis rejects the bytes — the caller then ends the block. */
BOOLEAN jit_decode(const UINT8 *ib, UINT8 mode, idec_t *dec)
{
    BOOLEAN is32m = (mode & 1u) != 0;
    BOOLEAN opsz = FALSE, adrsz = FALSE, reppfx = FALSE;
    int     seg_ovr = -1;
    UINT32  p = 0;
    for (;;) {                                   /* legacy prefix loop (mirror) */
        if (p >= 15) goto zyd_fallback;
        UINT8 pb = ib[p];
        if (pb == 0x66) { opsz = TRUE; p++; continue; }
        if (pb == 0x67) { adrsz = TRUE; p++; continue; }
        if (pb == 0x26) { seg_ovr = VM_SEG_ES; p++; continue; }
        if (pb == 0x2E) { seg_ovr = VM_SEG_CS; p++; continue; }
        if (pb == 0x36) { seg_ovr = VM_SEG_SS; p++; continue; }
        if (pb == 0x3E) { seg_ovr = VM_SEG_DS; p++; continue; }
        if (pb == 0x64) { seg_ovr = VM_SEG_FS; p++; continue; }
        if (pb == 0x65) { seg_ovr = VM_SEG_GS; p++; continue; }
        if (pb == 0xF0) { p++; continue; }          /* LOCK */
        if (pb == 0xF2 || pb == 0xF3) { reppfx = TRUE; p++; continue; } /* REP / SSE mand. prefix */
        break;
    }
    UINT8   op   = ib[p++];
    BOOLEAN op32 = is32m ^ opsz;
    BOOLEAN ad32 = is32m ^ adrsz;
    UINT8   wv   = op32 ? 4u : 2u;                  /* 'v' operand width */

    {
        if (reppfx) goto zyd_fallback;                       /* REP / SSE mandatory prefix → Zydis decodes it */
        __builtin_memset(dec, 0, sizeof(*dec));
        dec->mode = mode;
        if (op == 0x0F) {                           /* two-byte opcode */
            if (p >= 15) goto zyd_fallback;
            UINT8 op2 = ib[p++];
            if (op2 == 0xA0 || op2 == 0xA1 || op2 == 0xA8 || op2 == 0xA9) {  /* PUSH/POP FS/GS */
                dec->op[0].kind = LOP_REG; dec->op[0].rk = RK_SEG; dec->op[0].slot = (UINT8)((op2 < 0xA8) ? VM_SEG_FS : VM_SEG_GS); dec->op[0].width = 2;
                dec->mnemonic = (op2 & 1) ? ZYDIS_MNEMONIC_POP : ZYDIS_MNEMONIC_PUSH;
                dec->opcount = 1; dec->opw = wv;
                dec->addr32 = ad32 ? 1u : 0u; dec->ilen = (UINT8)p; return TRUE;
            }
            goto zyd_fallback;                                /* rest of 0F → custom/Zydis */
        }

        /* ---- MOV sreg: 8C (r/m16,Sreg) / 8E (Sreg,r/m16) ----------------------- */
        if (op == 0x8C || op == 0x8E) {
            dmodrm_t rmo; UINT8 regf;
            if (!decode_modrm(ib, &p, ad32, seg_ovr, 2, &rmo, &regf))
                goto zyd_fallback;
            if (regf > 5) goto zyd_fallback;                 /* 6/7 invalid → custom/Zydis */
            {   iop_t rmi = { rmo.is_reg ? LOP_REG : LOP_MEM, rmo.is_reg ? (UINT8)((op == 0x8C && op32) ? RK_GPR32 : RK_GPR16) : RK_NONE,
                              rmo.is_reg ? rmo.rm_slot : 0u, (UINT8)((op == 0x8C && rmo.is_reg && op32) ? 4u : 2u) };
                iop_t sgi = { LOP_REG, RK_SEG, regf, 2 };
                if (op == 0x8C) { dec->op[0] = rmi; dec->op[1] = sgi; }
                else            { dec->op[0] = sgi; dec->op[1] = rmi; } }
            dec->mnemonic = ZYDIS_MNEMONIC_MOV; dec->opcount = 2; dec->opw = wv;
            dec->addr32 = ad32 ? 1u : 0u; dec->ilen = (UINT8)p;
            return TRUE;
        }
        /* ---- PUSH/POP segment (1-byte): 06/0E/16/1E PUSH ; 07/17/1F POP --------- */
        {
            UINT16 mn = 0; int seg = -1;
            switch (op) {
            case 0x06: mn = ZYDIS_MNEMONIC_PUSH; seg = VM_SEG_ES; break;
            case 0x0E: mn = ZYDIS_MNEMONIC_PUSH; seg = VM_SEG_CS; break;
            case 0x16: mn = ZYDIS_MNEMONIC_PUSH; seg = VM_SEG_SS; break;
            case 0x1E: mn = ZYDIS_MNEMONIC_PUSH; seg = VM_SEG_DS; break;
            case 0x07: mn = ZYDIS_MNEMONIC_POP;  seg = VM_SEG_ES; break;
            case 0x17: mn = ZYDIS_MNEMONIC_POP;  seg = VM_SEG_SS; break;
            case 0x1F: mn = ZYDIS_MNEMONIC_POP;  seg = VM_SEG_DS; break;
            default: break;
            }
            if (seg >= 0) {
                dec->op[0].kind = LOP_REG; dec->op[0].rk = RK_SEG; dec->op[0].slot = (UINT8)seg; dec->op[0].width = 2;
                dec->mnemonic = mn; dec->opcount = 1; dec->opw = wv;
                dec->addr32 = ad32 ? 1u : 0u; dec->ilen = (UINT8)p;
                return TRUE;
            }
        }
        /* ---- INT imm8 (CD, vector zero-ext) ------------------------------------ */
        if (op == 0xCD) {
            { UINT64 vec_; if (!read_imm_zx(ib, &p, 1, &vec_)) goto zyd_fallback; }
            dec->op[0].kind = LOP_IMM; dec->op[0].width = 1;
            dec->mnemonic = ZYDIS_MNEMONIC_INT; dec->opcount = 1; dec->opw = wv;
            dec->addr32 = ad32 ? 1u : 0u; dec->ilen = (UINT8)p;
            return TRUE;
        }

        /* ---- no-operand group (g_optab XD_NOOPND) -------------------------------- */
        {
            const opdesc_t *od = &g_optab[op];
            if (od->mn16 != ZYDIS_MNEMONIC_INVALID && (od->flags & XD_NOOPND)) {
                dec->mnemonic   = (od->flags & XD_OSZMN) ? (op32 ? od->mn32 : od->mn16) : od->mn16;
                dec->opw        = op32 ? 4u : 2u;
                dec->addr32     = ad32 ? 1u : 0u;
                dec->opcount    = 0;
                dec->branch_far = (od->flags & XD_FAR) ? 1u : 0u;
                dec->ilen       = (UINT8)p;
                return TRUE;
            }
        }
        goto zyd_fallback;                                   /* not ported → Zydis */
    }
zyd_fallback:
    {   /* Zydis fallback — shapes the custom front-end doesn't claim (far-ptr loads
         * LES/LDS/LFS/LGS/LSS, rest of 0F, REP/SSE mandatory-prefix forms). */
        ZydisDecodedInstruction insn; ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        BOOLEAN is32 = (mode & 1u) != 0;
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(is32 ? &g_dec32 : &g_dec16, ib, 15, &insn, ops)))
            return FALSE;
        zydis_to_idec(&insn, ops, mode, dec);
        return TRUE;
    }
}
