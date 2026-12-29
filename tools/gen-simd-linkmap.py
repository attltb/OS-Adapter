#!/usr/bin/env python3
"""tools/gen-simd-linkmap.py — linkmap.tsv 의 MMX/SSE 행을 «낸다».

★집합은 `decode.c` 의 `mn_is_mmx`/`mn_is_sse` 가 위임 엔진에 보내던 그것이다 (+ MOVLPS/MOVHPS/
  MOVLPD/MOVHPD — `jit_simd_mem_form` 표가 든다).  조각은 «모양» 이 고른다:
    접두사 없음·MMX → SIMD_N / 접두사 없음·SSE → SIMD_S / 접두사 → SIMD_P,  imm8 은 `…I`,
    reg 폼은 SIMDR_…, EMMS 는 SIMDR_2.  같은 니모닉이 MMX/XMM 으로 갈리는 것은 `pfx=` 가 가른다.
사용: python3 tools/gen-simd-linkmap.py >> src/guest/cpu/x86/jit/dsl/linkmap.tsv  (생성 구간을 갈아 끼운다)
"""
MMX = """PADDB PADDW PADDD PADDSB PADDSW PADDUSB PADDUSW PSUBB PSUBW PSUBD PSUBSB PSUBSW PSUBUSB PSUBUSW
PAND PANDN POR PXOR PCMPEQB PCMPEQW PCMPEQD PCMPGTB PCMPGTW PCMPGTD PSLLW PSLLD PSLLQ PSRLW PSRLD PSRLQ
PSRAW PSRAD PMULLW PMULHW PMADDWD PUNPCKLBW PUNPCKLWD PUNPCKLDQ PUNPCKHBW PUNPCKHWD PUNPCKHDQ PACKSSWB
PACKUSWB PACKSSDW MOVQ PADDQ PSUBQ PAVGB PAVGW PMAXSW PMAXUB PMINSW PMINUB PMULHUW PMULUDQ PSADBW""".split()
# 접두사 없는 SSE (xmm) — sse_noprefix_op 의 op2 들의 니모닉
SSE_NP = """ADDPS SUBPS MULPS DIVPS MINPS MAXPS SQRTPS RCPPS RSQRTPS ANDPS ANDNPS ORPS XORPS UNPCKLPS UNPCKHPS
SHUFPS CMPPS MOVAPS MOVUPS CVTDQ2PS CVTPS2PD MOVLPS MOVHPS""".split()
# 접두사 있는 SSE/SSE2 — (66: *PD·정수 xmm·PSHUFD·CVTPS2DQ·CVTTPD2DQ·CVTPD2PS·PUNPCK?QDQ) (F3: *SS·PSHUFHW·CVTSS2SD·CVTTPS2DQ·CVTDQ2PD)
#   (F2: *SD·PSHUFLW·CVTSD2SS·CVTPD2DQ).  MMX 니모닉의 xmm 폼(66)은 위 MMX 목록이 pfx=66 행으로 든다.
SSE_P = """ADDPD SUBPD MULPD DIVPD MINPD MAXPD SQRTPD ANDPD ANDNPD ORPD XORPD UNPCKLPD UNPCKHPD SHUFPD CMPPD
MOVAPD MOVUPD MOVLPD MOVHPD CVTPS2DQ CVTTPD2DQ CVTPD2PS PSHUFD PUNPCKLQDQ PUNPCKHQDQ
ADDSS SUBSS MULSS DIVSS MINSS MAXSS SQRTSS RCPSS RSQRTSS CMPSS CVTSS2SD CVTTPS2DQ CVTDQ2PD PSHUFHW MOVSS
ADDSD SUBSD MULSD DIVSD MINSD MAXSD SQRTSD CMPSD CVTSD2SS CVTPD2DQ PSHUFLW MOVSD""".split()
IMM8 = set("CMPPS CMPPD CMPSS CMPSD SHUFPS SHUFPD PSHUFD PSHUFHW PSHUFLW".split())
SHIFT = set("PSLLW PSLLD PSLLQ PSRLW PSRLD PSRLQ PSRAW PSRAD".split())

def rows(mn, np_frag, p_frag):
    """np_frag = 접두사 없음 조각의 꼬리 (N|S) — None 이면 접두사 폼만."""
    out = []
    i8 = mn in IMM8
    combos = []
    if np_frag: combos.append(("0", np_frag))
    combos.append(("66,f3,f2", "P"))
    for pfx, t in combos:
        if not i8:
            out.append((mn, "k0=M pfx=%s" % pfx,        "X87", "SIMD_%s" % t))       # 저장 폼 (MOVQ m64 등)
            out.append((mn, "k1=M nop=2 pfx=%s" % pfx,  "X87", "SIMD_%s" % t))
            out.append((mn, "k0=R k1=R nop=2 pfx=%s" % pfx, "X87", "SIMDR_%s" % t))
        else:
            out.append((mn, "k1=M k2=I pfx=%s" % pfx,   "X87", "SIMD_%sI" % t))
            out.append((mn, "k0=R k1=R k2=I pfx=%s" % pfx, "X87", "SIMDR_%sI" % t))
        if mn in SHIFT:
            out.append((mn, "k0=R k1=I pfx=%s" % pfx,   "X87", "SIMDR_%sI" % t))
    return out

def main():
    print("# ── ★★MMX/SSE — «실리콘 위임» 조각.  ★생성됨: tools/gen-simd-linkmap.py ──────")
    print("#   접두사 없음·MMX → SIMD_N · 접두사 없음·SSE → SIMD_S · 접두사(66/F3/F2) → SIMD_P · imm8 → …I ·")
    print("#   reg 폼 → SIMDR_… · EMMS → SIMDR_2.  `pfx=` 가 같은 니모닉의 MMX/XMM 폼을 가른다 (idec_t.mpfx).")
    print("#   FXSAVE 는 아직 위임 엔진(`x87_simd`) — 별도 op 으로 뒤에.")
    seen = set()
    allrows = []
    for mn in MMX:    allrows += rows(mn, "N", "P")
    for mn in SSE_NP: allrows += rows(mn, "S", "P")
    for mn in SSE_P:  allrows += rows(mn, None, "P")
    for r in allrows:
        if r in seen: continue
        seen.add(r)
        print("\t".join(r))
    print("EMMS\t-\tX87\tSIMDR_2")
    print("# ── (MMX/SSE 생성 구간 끝) ──")

if __name__ == "__main__":
    main()
