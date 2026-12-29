#!/usr/bin/env python3
"""
tools/gen-testcpu.py — host-side test-template generator for the TESTCPU oracle.

The TESTCPU oracle (docs/cpu/DESIGN-TESTCPU-ORACLE.md) verifies the software
JIT's instruction correctness by diffing a per-instruction checksum
between a snapshot resumed under the native hypervisor (golden) and under
sustained JIT.  Each instruction "template" is a few raw machine-code
bytes that a generic self-modifying engine in the .COM splices between a
register-loading prologue and a register-capturing epilogue.

This generator is the ENCODING AUTHORITY for that template set.  A declarative
catalog (below) names, for every instruction form, the EXACT opcode bytes under
test.  nasm cannot be trusted to choose a specific encoding (e.g. `add ax,bx`
and `add bx,ax` both assemble to 0x01; `mov` never emits the 0x8B direction for
reg,reg; `shl ax,1` silently picks the D1 short form) — so each form either:

  * declares `asm` + `expect`: the generator assembles `asm` with nasm and
    ASSERTS the emitted bytes equal `expect` (a build failure on any nasm
    encoding drift), or
  * declares `raw`: bytes used verbatim, for encodings nasm will not emit.

Output: a C include `tools/tests/cpu/<mode>/testcpu_table[_<class>].inc` containing a
concatenated byte blob (TPL_BLOB) and a descriptor table (g_tests) the .COM
compiles in.  The .COM stays a generic engine; only this catalog changes.

Determinism: catalog order is the emission order, so the resulting checksums are
reproducible.  Re-running the generator must produce a byte-identical .inc.

Usage:
    tools/gen-testcpu.py --class int [--out tools/tests/cpu/real/testcpu_table.inc]
"""

import argparse
import os
import subprocess
import sys
import tempfile

# ---- defined FLAGS bits (mirror tools/tests/cpu/real/testcpu.c F_* / test_lib) -------
F_CF = 0x0001
F_PF = 0x0004
F_AF = 0x0010
F_ZF = 0x0040
F_SF = 0x0080
F_OF = 0x0800

MUL_UNDEF = F_SF | F_ZF | F_AF | F_PF                  # SF/ZF/AF/PF undefined after MUL/IMUL
SHF_UNDEF = F_AF | F_OF                                # AF undef; OF undef for count != 1
DIV_UNDEF = F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF    # all arith flags undefined after DIV/IDIV
AAA_UNDEF = F_OF | F_SF | F_ZF | F_PF                  # AAA/AAS: only AF,CF defined
AAM_UNDEF = F_OF | F_AF | F_CF                         # AAM/AAD: only SF,ZF,PF defined
DAA_UNDEF = F_OF                                       # DAA/DAS: OF undefined
BT_UNDEF  = F_OF | F_SF | F_AF | F_PF                  # BT*: CF=bit, ZF kept, rest undefined
BSF_UNDEF = F_CF | F_OF | F_SF | F_AF | F_PF           # BSF/BSR: only ZF defined

# Human-readable names for the undef mask, so the generated .inc carries the
# symbolic expression (not a bare hex number) for auditability.
_UNDEF_NAMES = [
    (DIV_UNDEF, "DIV_UNDEF"),
    (MUL_UNDEF, "MUL_UNDEF"),
    (SHF_UNDEF, "SHF_UNDEF"),
    (AAA_UNDEF, "AAA_UNDEF"),
    (AAM_UNDEF, "AAM_UNDEF"),
    (DAA_UNDEF, "DAA_UNDEF"),
    (BT_UNDEF,  "BT_UNDEF"),
    (BSF_UNDEF, "BSF_UNDEF"),
    (F_AF,      "F_AF"),
    (0,         "0"),
]


def undef_expr(mask):
    for value, name in _UNDEF_NAMES:
        if mask == value:
            return name
    # fall back to an OR of individual bits
    bits = [(F_CF, "F_CF"), (F_PF, "F_PF"), (F_AF, "F_AF"),
            (F_ZF, "F_ZF"), (F_SF, "F_SF"), (F_OF, "F_OF")]
    parts = [name for bit, name in bits if mask & bit]
    return " | ".join(parts) if parts else "0"


# ---- catalog entry ----------------------------------------------------------
class Form:
    """One instruction form under test.

    tag    : unique label; becomes the "[testcpu] <tag> cksum=" line.
    cls    : engine class ("int" = CLS_COMPUTE register/immediate operands).
    enc    : human/audit-readable opcode spec (e.g. "01 /r").
    asm    : nasm source assembled to obtain bytes (mutually exclusive with raw).
    expect : expected bytes from assembling `asm`; asserted at generation time.
    raw    : verbatim bytes, for encodings nasm will not emit.
    osz    : operand-size in bits (16 default; 32 prepends the 0x66 override and
             the asm must use the e-register form).
    undef  : output-flag bits left architecturally undefined (masked out).
    """

    def __init__(self, tag, cls, enc, asm=None, expect=None, raw=None,
                 osz=16, undef=0, mn=None, rnd=0, rnd_kind="RND_VALUE",
                 nosweep=0, asm32=None, raw32=None):
        # ★raw32 — raw 폼의 CS.D=1 쌍 (없으면 `--bits 32` 표에서 건너뛴다).  쓰는 곳: x87 env 폼.
        self.raw32 = raw32
        # ★asm32 — 「같은 폼의 **CS.D=1 쌍**」 (tcpuc32* 드라이버용).  `--bits 32` 일 때 `asm`
        #   대신 조립한다.  대부분의 폼은 같은 asm 을 BITS 32 로 조립하면 그대로 그 폼의
        #   32 비트 인코딩이 되지만(아래 §BITS), «스니펫»(ctl 의 call/pop 자기주소 계산 ·
        #   dw 슬롯 · push/ret 균형)은 16 비트 스택 폭을 전제해 32 비트에선 스택이 어긋나
        #   골든(실리콘)이 트리플 폴트한다 — 그 폼만 32 비트 몸을 따로 든다.  없으면 `asm`.
        self.asm32 = asm32
        # ★★nosweep — 「이 폼은 **차분 스윕으로 비교할 수 없다**」.
        #
        # 체크섬(전 프로그램)은 두 레그가 같은 역사를 갖지만, 스윕은 HV 레그가
        # **스냅샷에서 한 명령만 재생**한다.  그래서 재생 레그가 «가질 길이 없는»
        # 상태를 읽는 명령은 정의상 갈린다.  오늘 그것은 x87 의 **내부 포인터
        # 레지스터**(FIP/FCS/FOP/FDP/FDS)다: 64비트 호스트 실리콘이 그것을 기록도
        # `fxsave` round-trip 도 안 하므로 우리 스냅샷이 나를 수 없다
        # (`jit/fpu.c` 머리말이 그 한계를 이미 적어 뒀다).
        # ★「실패」가 아니라 «측정 불가» 이므로, **끄는 것이 아니라 이유를 적는 것**
        #   이다 — 로그에 폼마다 `sweep-skip` 한 줄이 남는다.
        self.nosweep = 1 if nosweep else 0
        self.tag = tag
        self.cls = cls
        self.enc = enc
        self.asm = asm
        self.expect = bytes(expect) if expect is not None else None
        self.raw = bytes(raw) if raw is not None else None
        self.osz = osz
        self.undef = undef
        # rnd: byte size of a TRAILING random immediate/displacement field in the
        # encoding (imm8/16/32 = ib/iw/id, disp8/16/32 = d8/d16/d32) that the
        # harness should vary per case, like the register inputs.  0 = none.
        # Declared explicitly (not parsed from enc — some enc comments are wrong,
        # e.g. lea_sib2d's "d32" is actually a disp8).  The field's offset is
        # derived as (template length - rnd), since x86 puts disp/imm last.
        if rnd not in (0, 1, 2, 3, 4):   # ★3 = disp16 + imm8 (SIMD mem·imm8 폼)
            raise ValueError(f"{tag}: rnd must be 0/1/2/3/4 (got {rnd})")
        self.rnd = rnd
        # rnd_kind: how to SAMPLE the random field (distribution, not a clamp).
        # "RND_VALUE" = uniform (shift counts, imul imm, LEA disp — every value is
        # a valid op); "RND_MEMOFF" = a real memory-access disp, sampled weighted
        # around the valid window so the budget isn't lost to deep-OOB faults.
        if rnd_kind not in ("RND_VALUE", "RND_MEMOFF", "RND_ABS16"):
            raise ValueError(f"{tag}: rnd_kind must be RND_VALUE/RND_MEMOFF/RND_ABS16 (got {rnd_kind!r})")
        self.rnd_kind = rnd_kind
        # mn: explicit mnemonic for the audit/coverage tools.  Needed when the
        # asm's first token isn't the instruction under test (snippets / raw).
        self.mn = mn
        self.snippet = (asm is not None and expect is None)
        if (asm is None) == (raw is None):
            raise ValueError(f"{tag}: exactly one of asm= / raw= required")
        # asm + expect = a single instruction with byte-exact assertion.
        # asm without expect = a SNIPPET (multi-instruction, e.g. a control-flow
        # structure with nasm-computed relative offsets) — assembled and used
        # verbatim, no byte assertion (the exact bytes depend on offsets).


# ---- catalog ----------------------------------------------------------------
# Stage 0: exactly the 13 forms the current hand-written testcpu.c carries, so
# the generated pipeline reproduces the locked golden checksums byte-identically
# before any expansion.  (DESIGN-TESTCPU-ORACLE.md §7, §8.)
CATALOG = [
    # --- 16-bit operand-size forms ---
    Form("add",  "int", "01 /r", asm="add ax,bx", expect=[0x01, 0xD8], undef=0),
    Form("sub",  "int", "29 /r", asm="sub ax,bx", expect=[0x29, 0xD8], undef=0),
    Form("and",  "int", "21 /r", asm="and ax,bx", expect=[0x21, 0xD8], undef=F_AF),
    Form("or",   "int", "09 /r", asm="or ax,bx",  expect=[0x09, 0xD8], undef=F_AF),
    Form("xor",  "int", "31 /r", asm="xor ax,bx", expect=[0x31, 0xD8], undef=F_AF),
    Form("imul", "int", "F7 /5", asm="imul si",   expect=[0xF7, 0xEE], undef=MUL_UNDEF),
    Form("mul",  "int", "F7 /4", asm="mul si",    expect=[0xF7, 0xE6], undef=MUL_UNDEF),
    Form("cwd",  "int", "99",    asm="cwd",        expect=[0x99],       undef=0),
    Form("shl",  "int", "D3 /4", asm="shl ax,cl", expect=[0xD3, 0xE0], undef=SHF_UNDEF),
    Form("shr",  "int", "D3 /5", asm="shr ax,cl", expect=[0xD3, 0xE8], undef=SHF_UNDEF),
    Form("sar",  "int", "D3 /7", asm="sar ax,cl", expect=[0xD3, 0xF8], undef=SHF_UNDEF),
    Form("inc",  "int", "40+r",  asm="inc ax",    expect=[0x40],       undef=0),
    Form("neg",  "int", "F7 /3", asm="neg ax",    expect=[0xF7, 0xD8], undef=0),
    # --- 32-bit operand-size forms (0x66 prefix; nasm emits it for e-regs) ---
    Form("add32",  "int", "66 01 /r", asm="add eax,ebx", expect=[0x66, 0x01, 0xD8], osz=32, undef=0),
    Form("sub32",  "int", "66 29 /r", asm="sub eax,ebx", expect=[0x66, 0x29, 0xD8], osz=32, undef=0),
    Form("and32",  "int", "66 21 /r", asm="and eax,ebx", expect=[0x66, 0x21, 0xD8], osz=32, undef=F_AF),
    Form("or32",   "int", "66 09 /r", asm="or eax,ebx",  expect=[0x66, 0x09, 0xD8], osz=32, undef=F_AF),
    Form("xor32",  "int", "66 31 /r", asm="xor eax,ebx", expect=[0x66, 0x31, 0xD8], osz=32, undef=F_AF),
    Form("imul32", "int", "66 F7 /5", asm="imul esi",    expect=[0x66, 0xF7, 0xEE], osz=32, undef=MUL_UNDEF),
    Form("mul32",  "int", "66 F7 /4", asm="mul esi",     expect=[0x66, 0xF7, 0xE6], osz=32, undef=MUL_UNDEF),
    Form("cdq",    "int", "66 99",    asm="cdq",          expect=[0x66, 0x99],       osz=32, undef=0),
    Form("shl32",  "int", "66 D3 /4", asm="shl eax,cl",  expect=[0x66, 0xD3, 0xE0], osz=32, undef=SHF_UNDEF),
    Form("shr32",  "int", "66 D3 /5", asm="shr eax,cl",  expect=[0x66, 0xD3, 0xE8], osz=32, undef=SHF_UNDEF),
    Form("sar32",  "int", "66 D3 /7", asm="sar eax,cl",  expect=[0x66, 0xD3, 0xF8], osz=32, undef=SHF_UNDEF),
    Form("inc32",  "int", "66 40+r",  asm="inc eax",     expect=[0x66, 0x40],       osz=32, undef=0),
    Form("neg32",  "int", "66 F7 /3", asm="neg eax",     expect=[0x66, 0xF7, 0xD8], osz=32, undef=0),
    # --- divide: exercises the synchronous #DE fault path (divisor 0 and
    #     quotient-overflow cases emerge from the input sweep; g_fault_vec is
    #     folded into the checksum so HV vs jit must agree on which fault). ---
    # DIV/IDIV: divide-by-zero is a DISTINCT handler branch (div_oneop returns early
    # on a zero divisor → #DE), a degenerate path that does no division at all — so
    # it gets its own deterministic form, separate from the real-division path, the
    # same way 16- vs 32-bit operands are separate forms.  The main forms force a
    # NON-zero divisor (`or bx,1`); the *_z forms force a ZERO divisor (`xor bx,bx`).
    # Both #DE-raising cases vector INT 0 through the IVT and the fold captures
    # g_fault_vec, so each path is checked on its own.  (Quotient-overflow #DE still
    # rides the divisor!=0 forms as part of real division.)
    Form("div",    "int", "F7 /6 (divisor!=0)",    mn="div",  asm="or bx,1\ndiv bx",      undef=DIV_UNDEF),
    Form("idiv",   "int", "F7 /7 (divisor!=0)",    mn="idiv", asm="or bx,1\nidiv bx",     undef=DIV_UNDEF),
    Form("div32",  "int", "66 F7 /6 (divisor!=0)", mn="div",  asm="or ebx,1\ndiv ebx",    osz=32, undef=DIV_UNDEF),
    Form("idiv32", "int", "66 F7 /7 (divisor!=0)", mn="idiv", asm="or ebx,1\nidiv ebx",   osz=32, undef=DIV_UNDEF),
    Form("div_z",    "int", "F7 /6 (divisor==0 → #DE)",    mn="div",  asm="xor bx,bx\ndiv bx",     undef=DIV_UNDEF),
    Form("idiv_z",   "int", "F7 /7 (divisor==0 → #DE)",    mn="idiv", asm="xor bx,bx\nidiv bx",    undef=DIV_UNDEF),
    Form("div_z32",  "int", "66 F7 /6 (divisor==0 → #DE)", mn="div",  asm="xor ebx,ebx\ndiv ebx",  osz=32, undef=DIV_UNDEF),
    Form("idiv_z32", "int", "66 F7 /7 (divisor==0 → #DE)", mn="idiv", asm="xor ebx,ebx\nidiv ebx", osz=32, undef=DIV_UNDEF),

    # --- Stage 2 batch 1: ALU completions (carry-in / compare / test / bitwise
    #     / dec / exchange), sign-extend, rotates, and the shift count-form
    #     distinction.  All register-operand (the existing CLS_COMPUTE engine). ---
    Form("adc",    "int", "11 /r",    asm="adc ax,bx",   expect=[0x11, 0xD8], undef=0),
    Form("adc32",  "int", "66 11 /r", asm="adc eax,ebx", expect=[0x66, 0x11, 0xD8], osz=32, undef=0),
    Form("sbb",    "int", "19 /r",    asm="sbb ax,bx",   expect=[0x19, 0xD8], undef=0),
    Form("sbb32",  "int", "66 19 /r", asm="sbb eax,ebx", expect=[0x66, 0x19, 0xD8], osz=32, undef=0),
    Form("cmp",    "int", "39 /r",    asm="cmp ax,bx",   expect=[0x39, 0xD8], undef=0),
    Form("cmp32",  "int", "66 39 /r", asm="cmp eax,ebx", expect=[0x66, 0x39, 0xD8], osz=32, undef=0),
    Form("test",   "int", "85 /r",    asm="test ax,bx",  expect=[0x85, 0xD8], undef=F_AF),
    Form("test32", "int", "66 85 /r", asm="test eax,ebx", expect=[0x66, 0x85, 0xD8], osz=32, undef=F_AF),
    Form("not",    "int", "F7 /2",    asm="not ax",      expect=[0xF7, 0xD0], undef=0),
    Form("not32",  "int", "66 F7 /2", asm="not eax",     expect=[0x66, 0xF7, 0xD0], osz=32, undef=0),
    Form("dec",    "int", "48+r",     asm="dec ax",      expect=[0x48], undef=0),
    Form("dec32",  "int", "66 48+r",  asm="dec eax",     expect=[0x66, 0x48], osz=32, undef=0),
    Form("xchg",   "int", "87 /r",    asm="xchg bx,cx",  expect=[0x87, 0xD9], undef=0),
    Form("xchg32", "int", "66 87 /r", asm="xchg ebx,ecx", expect=[0x66, 0x87, 0xD9], osz=32, undef=0),
    Form("cbw",    "int", "98",       asm="cbw",         expect=[0x98], undef=0),
    Form("cwde",   "int", "66 98",    asm="cwde",        expect=[0x66, 0x98], osz=32, undef=0),
    # rotates by CL: CF defined, OF defined only for count==1 → mask OF; SF/ZF/AF/PF preserved
    Form("rol",    "int", "D3 /0",    asm="rol ax,cl",   expect=[0xD3, 0xC0], undef=F_OF),
    Form("rol32",  "int", "66 D3 /0", asm="rol eax,cl",  expect=[0x66, 0xD3, 0xC0], osz=32, undef=F_OF),
    Form("ror",    "int", "D3 /1",    asm="ror ax,cl",   expect=[0xD3, 0xC8], undef=F_OF),
    Form("ror32",  "int", "66 D3 /1", asm="ror eax,cl",  expect=[0x66, 0xD3, 0xC8], osz=32, undef=F_OF),
    Form("rcl",    "int", "D3 /2",    asm="rcl ax,cl",   expect=[0xD3, 0xD0], undef=F_OF),
    Form("rcl32",  "int", "66 D3 /2", asm="rcl eax,cl",  expect=[0x66, 0xD3, 0xD0], osz=32, undef=F_OF),
    Form("rcr",    "int", "D3 /3",    asm="rcr ax,cl",   expect=[0xD3, 0xD8], undef=F_OF),
    Form("rcr32",  "int", "66 D3 /3", asm="rcr eax,cl",  expect=[0x66, 0xD3, 0xD8], osz=32, undef=F_OF),
    # shift count-form distinction: D1 (count=1, OF DEFINED) vs C1 (imm, OF undef)
    Form("shl_1",   "int", "D1 /4",    asm="shl ax,1",   expect=[0xD1, 0xE0], undef=F_AF),
    Form("shl_imm", "int", "C1 /4 ib", asm="shl ax,5",   expect=[0xC1, 0xE0, 0x05], undef=SHF_UNDEF, rnd=1),

    # --- Stage 2 batch 2: SETcc, sign/zero-extend, decimal adjust, flag
    #     transfer, byte-swap, bit-test.  SETcc/MOVZX/MOVSX are implemented;
    #     the decimal/flag/bit ops populate the jit work queue. ---
    # SETcc r/m8 (dest AL): result 0/1 from flags, no flags changed
    Form("seto",   "int", "0F 90 /0", asm="seto al",   expect=[0x0F, 0x90, 0xC0], undef=0),
    Form("setno",  "int", "0F 91 /0", asm="setno al",  expect=[0x0F, 0x91, 0xC0], undef=0),
    Form("setb",   "int", "0F 92 /0", asm="setb al",   expect=[0x0F, 0x92, 0xC0], undef=0),
    Form("setnb",  "int", "0F 93 /0", asm="setnb al",  expect=[0x0F, 0x93, 0xC0], undef=0),
    Form("setz",   "int", "0F 94 /0", asm="setz al",   expect=[0x0F, 0x94, 0xC0], undef=0),
    Form("setnz",  "int", "0F 95 /0", asm="setnz al",  expect=[0x0F, 0x95, 0xC0], undef=0),
    Form("setbe",  "int", "0F 96 /0", asm="setbe al",  expect=[0x0F, 0x96, 0xC0], undef=0),
    Form("setnbe", "int", "0F 97 /0", asm="setnbe al", expect=[0x0F, 0x97, 0xC0], undef=0),
    Form("sets",   "int", "0F 98 /0", asm="sets al",   expect=[0x0F, 0x98, 0xC0], undef=0),
    Form("setns",  "int", "0F 99 /0", asm="setns al",  expect=[0x0F, 0x99, 0xC0], undef=0),
    Form("setp",   "int", "0F 9A /0", asm="setp al",   expect=[0x0F, 0x9A, 0xC0], undef=0),
    Form("setnp",  "int", "0F 9B /0", asm="setnp al",  expect=[0x0F, 0x9B, 0xC0], undef=0),
    Form("setl",   "int", "0F 9C /0", asm="setl al",   expect=[0x0F, 0x9C, 0xC0], undef=0),
    Form("setnl",  "int", "0F 9D /0", asm="setnl al",  expect=[0x0F, 0x9D, 0xC0], undef=0),
    Form("setle",  "int", "0F 9E /0", asm="setle al",  expect=[0x0F, 0x9E, 0xC0], undef=0),
    Form("setnle", "int", "0F 9F /0", asm="setnle al", expect=[0x0F, 0x9F, 0xC0], undef=0),
    # MOVZX / MOVSX (no flags)
    Form("movzx",     "int", "0F B6 /r", asm="movzx ax,bl",  expect=[0x0F, 0xB6, 0xC3], undef=0),
    Form("movsx",     "int", "0F BE /r", asm="movsx ax,bl",  expect=[0x0F, 0xBE, 0xC3], undef=0),
    Form("movzx32b",  "int", "66 0F B6 /r", asm="movzx eax,bl", expect=[0x66, 0x0F, 0xB6, 0xC3], osz=32, undef=0),
    Form("movsx32b",  "int", "66 0F BE /r", asm="movsx eax,bl", expect=[0x66, 0x0F, 0xBE, 0xC3], osz=32, undef=0),
    Form("movzx32w",  "int", "66 0F B7 /r", asm="movzx eax,bx", expect=[0x66, 0x0F, 0xB7, 0xC3], osz=32, undef=0),
    Form("movsx32w",  "int", "66 0F BF /r", asm="movsx eax,bx", expect=[0x66, 0x0F, 0xBF, 0xC3], osz=32, undef=0),
    # decimal adjust (operate on AL/AH, consume AF/CF input)
    Form("aaa",  "int", "37",    asm="aaa", expect=[0x37], undef=AAA_UNDEF),
    Form("aas",  "int", "3F",    asm="aas", expect=[0x3F], undef=AAA_UNDEF),
    Form("aam",  "int", "D4 0A", asm="aam", expect=[0xD4, 0x0A], undef=AAM_UNDEF),
    Form("aad",  "int", "D5 0A", asm="aad", expect=[0xD5, 0x0A], undef=AAM_UNDEF),
    # --- blind-spot round (2026-06-06): AAM/AAD with base≠10 (random imm8;
    # ~1/256 of the cases hit base=0 = the AAM #DE path, vectored in-jit
    # like DIV's) + the byte-width groups (D0/D2/C0/F6) the word/dword set
    # never touched + byte reg-reg ALU/XCHG/CMPXCHG rows. ---
    Form("aam_imm", "int", "D4 ib", mn="aam", asm="aam 7", expect=[0xD4, 0x07], undef=AAM_UNDEF, rnd=1),
    # ★AAM 의 «거절» 경로 — 밑수 0 이면 #DE (`div_z` 부류의 AAM 판).  `aam_imm` 의
    #   난수 밑수는 0 을 거의 안 뽑으므로, 이 폼이 없으면 AAM 의 #DE 경로를 아무것도
    #   안 태운 채 검증기가 «통과» 를 낸다.  폼이 빠졌으면 새 .COM 이 아니라
    #   **표에 줄을 더한다**.
    Form("aam_z", "int", "D4 00 (base==0 → #DE)", mn="aam", asm="db 0D4h, 000h",
         expect=[0xD4, 0x00], undef=AAM_UNDEF),
    Form("aad_imm", "int", "D5 ib", mn="aad", asm="aad 7", expect=[0xD5, 0x07], undef=AAM_UNDEF, rnd=1),
    Form("shlb_1",   "int", "D0 /4",    asm="shl bl,1",  expect=[0xD0, 0xE3], undef=F_AF),
    Form("sarb_1",   "int", "D0 /7",    asm="sar bl,1",  expect=[0xD0, 0xFB], undef=F_AF),
    Form("shlb",     "int", "D2 /4",    asm="shl bl,cl", expect=[0xD2, 0xE3], undef=SHF_UNDEF),
    Form("shrb",     "int", "D2 /5",    asm="shr bl,cl", expect=[0xD2, 0xEB], undef=SHF_UNDEF),
    Form("rolb",     "int", "D2 /0",    asm="rol bl,cl", expect=[0xD2, 0xC3], undef=DAA_UNDEF),
    Form("rcrb",     "int", "D2 /3",    asm="rcr bl,cl", expect=[0xD2, 0xDB], undef=DAA_UNDEF),
    Form("shlb_imm", "int", "C0 /4 ib", asm="shl bl,5",  expect=[0xC0, 0xE3, 0x05], undef=SHF_UNDEF, rnd=1),
    Form("rorb_imm", "int", "C0 /1 ib", asm="ror bl,5",  expect=[0xC0, 0xCB, 0x05], undef=DAA_UNDEF, rnd=1),
    Form("mulb",   "int", "F6 /4", asm="mul bl",  expect=[0xF6, 0xE3], undef=MUL_UNDEF),
    Form("imulb",  "int", "F6 /5", asm="imul bl", expect=[0xF6, 0xEB], undef=MUL_UNDEF),
    Form("divb",   "int", "F6 /6 (divisor!=0)",      mn="div",  asm="or bl,1\ndiv bl",   undef=DIV_UNDEF),
    Form("idivb",  "int", "F6 /7 (divisor!=0)",      mn="idiv", asm="or bl,1\nidiv bl",  undef=DIV_UNDEF),
    Form("divb_z", "int", "F6 /6 (divisor==0 → #DE)", mn="div", asm="xor bl,bl\ndiv bl", undef=DIV_UNDEF),
    Form("addb_rr",  "int", "00 /r",    asm="add bl,al",     expect=[0x00, 0xC3], undef=0),
    Form("xorb_rr",  "int", "30 /r",    asm="xor bl,al",     expect=[0x30, 0xC3], undef=F_AF),
    Form("cmpb_rr",  "int", "38 /r",    asm="cmp bl,al",     expect=[0x38, 0xC3], undef=0),
    Form("xchgb",    "int", "86 /r",    asm="xchg bl,al",    expect=[0x86, 0xD8], undef=0),
    Form("cmpxchgb", "int", "0F B0 /r", asm="cmpxchg bl,cl", expect=[0x0F, 0xB0, 0xCB], undef=0),
    Form("daa",  "int", "27",    asm="daa", expect=[0x27], undef=DAA_UNDEF),
    Form("das",  "int", "2F",    asm="das", expect=[0x2F], undef=DAA_UNDEF),
    # flag<->AH transfer
    Form("sahf", "int", "9E", asm="sahf", expect=[0x9E], undef=0),
    Form("lahf", "int", "9F", asm="lahf", expect=[0x9F], undef=0),
    # byte swap (32-bit), no flags
    Form("bswap", "int", "66 0F C8+r", asm="bswap eax", expect=[0x66, 0x0F, 0xC8], osz=32, undef=0),
    # bit test (reg,reg): CF = selected bit, ZF kept, OF/SF/AF/PF undefined
    Form("bt",   "int", "0F A3 /r", asm="bt ax,bx",  expect=[0x0F, 0xA3, 0xD8], undef=BT_UNDEF),
    Form("bts",  "int", "0F AB /r", asm="bts ax,bx", expect=[0x0F, 0xAB, 0xD8], undef=BT_UNDEF),
    Form("btr",  "int", "0F B3 /r", asm="btr ax,bx", expect=[0x0F, 0xB3, 0xD8], undef=BT_UNDEF),
    Form("btc",  "int", "0F BB /r", asm="btc ax,bx", expect=[0x0F, 0xBB, 0xD8], undef=BT_UNDEF),
    # bit test (reg,imm8) — 0F BA /4..7 ib.  ★같은 셈의 «다른 인코딩» 이다: 비트
    # 번호가 레지스터가 아니라 즉치라 마스크가 번역 시점에 상수로 접힌다.  이 폼이
    # 없으면 imm 갈래는 아무도 안 본다.
    Form("bt_i",  "int", "0F BA /4 ib", asm="bt  ax,5",  expect=[0x0F, 0xBA, 0xE0, 0x05], undef=BT_UNDEF),
    Form("bts_i", "int", "0F BA /5 ib", asm="bts ax,5",  expect=[0x0F, 0xBA, 0xE8, 0x05], undef=BT_UNDEF),
    Form("btr_i", "int", "0F BA /6 ib", asm="btr ax,5",  expect=[0x0F, 0xBA, 0xF0, 0x05], undef=BT_UNDEF),
    Form("btc_i", "int", "0F BA /7 ib", asm="btc ax,5",  expect=[0x0F, 0xBA, 0xF8, 0x05], undef=BT_UNDEF),
    # 폭 32 · 비트번호가 폭을 넘는 자리 (17 & 31) — 마스킹 규칙이 사는 곳
    Form("btc_i32", "int", "66 0F BA /7 ib", asm="btc eax,17",
         expect=[0x66, 0x0F, 0xBA, 0xF8, 0x11], osz=32, undef=BT_UNDEF),

    # --- Stage 2 batch 3: IMUL 2/3-operand forms, shift/rotate count-form
    #     matrix (§5 encoding completeness — by-1 D1 defines OF, by-imm C1 does
    #     not), and the trivial flag ops. ---
    # IMUL 2-op (0F AF) and 3-op (6B imm8 / 69 imm16/32): OF,CF defined; SF/ZF/AF/PF undef
    Form("imul2",     "int", "0F AF /r",   asm="imul ax,bx",        expect=[0x0F, 0xAF, 0xC3], undef=MUL_UNDEF),
    Form("imul3b",    "int", "6B /r ib",   asm="imul ax,bx,5",      expect=[0x6B, 0xC3, 0x05], undef=MUL_UNDEF, rnd=1),
    Form("imul3w",    "int", "69 /r iw",   asm="imul ax,bx,1000",   expect=[0x69, 0xC3, 0xE8, 0x03], undef=MUL_UNDEF, rnd=2),
    Form("imul2_32",  "int", "66 0F AF /r", asm="imul eax,ebx",     expect=[0x66, 0x0F, 0xAF, 0xC3], osz=32, undef=MUL_UNDEF),
    Form("imul3b_32", "int", "66 6B /r ib", asm="imul eax,ebx,5",   expect=[0x66, 0x6B, 0xC3, 0x05], osz=32, undef=MUL_UNDEF, rnd=1),
    Form("imul3d_32", "int", "66 69 /r id", asm="imul eax,ebx,100000", expect=[0x66, 0x69, 0xC3, 0xA0, 0x86, 0x01, 0x00], osz=32, undef=MUL_UNDEF, rnd=4),
    # shift count forms: by 1 (D1, OF defined → undef=F_AF) vs by imm (C1, OF undef → SHF_UNDEF)
    Form("shr_1",   "int", "D1 /5",    asm="shr ax,1", expect=[0xD1, 0xE8], undef=F_AF),
    Form("shr_imm", "int", "C1 /5 ib", asm="shr ax,5", expect=[0xC1, 0xE8, 0x05], undef=SHF_UNDEF, rnd=1),
    Form("sar_1",   "int", "D1 /7",    asm="sar ax,1", expect=[0xD1, 0xF8], undef=F_AF),
    Form("sar_imm", "int", "C1 /7 ib", asm="sar ax,5", expect=[0xC1, 0xF8, 0x05], undef=SHF_UNDEF, rnd=1),
    # rotate by 1 (D1): CF and OF both defined → undef=0 (vs by-CL where OF undef)
    Form("rol_1",  "int", "D1 /0", asm="rol ax,1", expect=[0xD1, 0xC0], undef=0),
    Form("ror_1",  "int", "D1 /1", asm="ror ax,1", expect=[0xD1, 0xC8], undef=0),
    Form("rcl_1",  "int", "D1 /2", asm="rcl ax,1", expect=[0xD1, 0xD0], undef=0),
    Form("rcr_1",  "int", "D1 /3", asm="rcr ax,1", expect=[0xD1, 0xD8], undef=0),
    # flag ops
    Form("clc", "int", "F8", asm="clc", expect=[0xF8], undef=0),
    Form("stc", "int", "F9", asm="stc", expect=[0xF9], undef=0),
    Form("cmc", "int", "F5", asm="cmc", expect=[0xF5], undef=0),
    Form("cld", "int", "FC", asm="cld", expect=[0xFC], undef=0),
    Form("std", "int", "FD", asm="std", expect=[0xFD], undef=0),
    Form("nop", "int", "90", asm="nop", expect=[0x90], undef=0),

    # ===== CLS_MEM (testcpu-mem.com): memory-operand forms =====
    # Register operand = AX/CX/DX; the mem engine points BX/BP at scratch+CENTER
    # and zeroes SI/DI, so every register-based addressing mode lands in scratch.
    # Direction: _mr = mem<-reg (op r/m,reg), _rm = reg<-mem (op reg,r/m).
    Form("mov_mr",  "mem", "89 /r", asm="mov [bx], ax", expect=[0x89, 0x07], undef=0),
    Form("mov_rm",  "mem", "8B /r", asm="mov ax, [bx]", expect=[0x8B, 0x07], undef=0),
    Form("add_mr",  "mem", "01 /r", asm="add [bx], ax", expect=[0x01, 0x07], undef=0),
    Form("add_rm",  "mem", "03 /r", asm="add ax, [bx]", expect=[0x03, 0x07], undef=0),
    Form("sub_mr",  "mem", "29 /r", asm="sub [bx], cx", expect=[0x29, 0x0F], undef=0),
    Form("sub_rm",  "mem", "2B /r", asm="sub cx, [bx]", expect=[0x2B, 0x0F], undef=0),
    Form("and_mr",  "mem", "21 /r", asm="and [bx], dx", expect=[0x21, 0x17], undef=F_AF),
    Form("and_rm",  "mem", "23 /r", asm="and ax, [bx]", expect=[0x23, 0x07], undef=F_AF),
    Form("or_mr",   "mem", "09 /r", asm="or [bx], ax",  expect=[0x09, 0x07], undef=F_AF),
    Form("or_rm",   "mem", "0B /r", asm="or ax, [bx]",  expect=[0x0B, 0x07], undef=F_AF),
    Form("xor_mr",  "mem", "31 /r", asm="xor [bx], ax", expect=[0x31, 0x07], undef=F_AF),
    Form("xor_rm",  "mem", "33 /r", asm="xor ax, [bx]", expect=[0x33, 0x07], undef=F_AF),
    Form("adc_rm",  "mem", "13 /r", asm="adc ax, [bx]", expect=[0x13, 0x07], undef=0),
    Form("sbb_mr",  "mem", "19 /r", asm="sbb [bx], cx", expect=[0x19, 0x0F], undef=0),
    Form("cmp_mr",  "mem", "39 /r", asm="cmp [bx], ax", expect=[0x39, 0x07], undef=0),
    Form("cmp_rm",  "mem", "3B /r", asm="cmp ax, [bx]", expect=[0x3B, 0x07], undef=0),
    Form("test_m",  "mem", "85 /r", asm="test [bx], ax", expect=[0x85, 0x07], undef=F_AF),
    # 8-bit operand
    Form("addb_mr", "mem", "00 /r", asm="add [bx], al", expect=[0x00, 0x07], undef=0),
    Form("addb_rm", "mem", "02 /r", asm="add al, [bx]", expect=[0x02, 0x07], undef=0),
    # addressing-mode coverage (reg<-mem, AX)
    Form("add_bxsi",   "mem", "03 /0 [bx+si]",     asm="add ax, [bx+si]",   expect=[0x03, 0x00], undef=0),
    Form("add_bpdi",   "mem", "03 /0 [bp+di]",     asm="add ax, [bp+di]",   expect=[0x03, 0x03], undef=0),
    Form("add_bxd8",   "mem", "03 /1 [bx]+d8",     asm="add ax, [bx+4]",    expect=[0x03, 0x47, 0x04], undef=0, rnd=1, rnd_kind="RND_MEMOFF"),
    Form("add_bxsid8", "mem", "03 /1 [bx+si]+d8",  asm="add ax, [bx+si+8]", expect=[0x03, 0x40, 0x08], undef=0, rnd=1, rnd_kind="RND_MEMOFF"),
    # --- Stage 3 batch 2: immediate-to-memory, unary-on-memory, shift-on-memory,
    #     and mul/div-on-memory (the latter also exercises the #DE fault path via
    #     a memory divisor).  All BX-based addressing (no disp patching). ---
    # immediate to memory
    Form("addi8_m", "mem", "83 /0 ib", asm="add word [bx], 5",      expect=[0x83, 0x07, 0x05], undef=0),
    Form("addi_m",  "mem", "81 /0 iw", asm="add word [bx], 0x1234", expect=[0x81, 0x07, 0x34, 0x12], undef=0),
    Form("cmpi_m",  "mem", "81 /7 iw", asm="cmp word [bx], 0x1234", expect=[0x81, 0x3F, 0x34, 0x12], undef=0),
    Form("andi_m",  "mem", "81 /4 iw", asm="and word [bx], 0x0f0f", expect=[0x81, 0x27, 0x0F, 0x0F], undef=F_AF),
    Form("testi_m", "mem", "F7 /0 iw", asm="test word [bx], 0x1234", expect=[0xF7, 0x07, 0x34, 0x12], undef=F_AF),
    Form("movi_m",  "mem", "C7 /0 iw", asm="mov word [bx], 0x1234", expect=[0xC7, 0x07, 0x34, 0x12], undef=0),
    Form("movib_m", "mem", "C6 /0 ib", asm="mov byte [bx], 0x12",   expect=[0xC6, 0x07, 0x12], undef=0),
    # unary on memory
    Form("inc_m",   "mem", "FF /0", asm="inc word [bx]", expect=[0xFF, 0x07], undef=0),
    Form("dec_m",   "mem", "FF /1", asm="dec word [bx]", expect=[0xFF, 0x0F], undef=0),
    Form("neg_m",   "mem", "F7 /3", asm="neg word [bx]", expect=[0xF7, 0x1F], undef=0),
    Form("not_m",   "mem", "F7 /2", asm="not word [bx]", expect=[0xF7, 0x17], undef=0),
    Form("incb_m",  "mem", "FE /0", asm="inc byte [bx]", expect=[0xFE, 0x07], undef=0),
    # shift on memory
    Form("shl1_m",  "mem", "D1 /4", asm="shl word [bx], 1",  expect=[0xD1, 0x27], undef=F_AF),
    Form("shlcl_m", "mem", "D3 /4", asm="shl word [bx], cl", expect=[0xD3, 0x27], undef=SHF_UNDEF),
    Form("shrcl_m", "mem", "D3 /5", asm="shr word [bx], cl", expect=[0xD3, 0x2F], undef=SHF_UNDEF),
    Form("sar1_m",  "mem", "D1 /7", asm="sar word [bx], 1",  expect=[0xD1, 0x3F], undef=F_AF),
    Form("rolcl_m", "mem", "D3 /0", asm="rol word [bx], cl", expect=[0xD3, 0x07], undef=F_OF),
    # mul/div on memory (DX:AX); div/idiv also take the #DE fault path
    Form("mul_m",   "mem", "F7 /4", asm="mul word [bx]",  expect=[0xF7, 0x27], undef=MUL_UNDEF),
    Form("imul_m",  "mem", "F7 /5", asm="imul word [bx]", expect=[0xF7, 0x2F], undef=MUL_UNDEF),
    Form("div_m",   "mem", "F7 /6", asm="div word [bx]",  expect=[0xF7, 0x37], undef=DIV_UNDEF),
    Form("idiv_m",  "mem", "F7 /7", asm="idiv word [bx]", expect=[0xF7, 0x3F], undef=DIV_UNDEF),
    # SGDT/SIDT: store GDTR/IDTR (limit+base) to memory (deterministic guest state).
    # BOUND: #BR if AX outside [mem],[mem+2] — exercises the fault path.
    # XLAT: AL = [BX+AL]; mask AL to keep the lookup in the seeded window.
    Form("sgdt",  "mem", "0F 01 /0", asm="sgdt [bx]",     expect=[0x0F, 0x01, 0x07], undef=0),
    Form("sidt",  "mem", "0F 01 /1", asm="sidt [bx]",     expect=[0x0F, 0x01, 0x0F], undef=0),
    Form("bound", "mem", "62 /r",    asm="bound ax,[bx]", expect=[0x62, 0x07], undef=0),
    Form("xlat",  "mem", "D7", mn="xlat", undef=DIV_UNDEF, asm="and al,0x1f\nxlat"),
    # ── 시스템·비트 스캔 명령의 «성공 경로» 폼.  이 표는
    #   tcpumem(리얼)과 tcpumemp(PM CPL0)가 같이 쓰므로 두 모드가 한 번에 덮인다;
    #   CPL3/V86 의 #GP 갈래는 tcpupriv/tcpuv86p 가 이미 든다.
    # BSF/BSR 의 «메모리 원천» (레지스터 폼은 int 표에 있다).
    #   원천 0 이면 ZF=1 · 목적지 «그대로» (경계 시드가 0 을 준다).
    Form("bsf_m",   "mem", "0F BC /r",    asm="bsf ax,[bx]",  expect=[0x0F, 0xBC, 0x07], undef=BSF_UNDEF),
    Form("bsr_m",   "mem", "0F BD /r",    asm="bsr ax,[bx]",  expect=[0x0F, 0xBD, 0x07], undef=BSF_UNDEF),
    Form("bsf32_m", "mem", "66 0F BC /r", asm="bsf eax,[bx]", expect=[0x66, 0x0F, 0xBC, 0x07], osz=32, undef=BSF_UNDEF),
    Form("bsr32_m", "mem", "66 0F BD /r", asm="bsr eax,[bx]", expect=[0x66, 0x0F, 0xBD, 0x07], osz=32, undef=BSF_UNDEF),
    # LGDT/LIDT m16&32 — «성공 경로»: 지금 것을 [bx+8] 에 두고, [bx] 의 난수를
    #   싣고, 실린 것을 [bx+16] 에 내려 관측한 뒤 되돌린다.  16 비트 폼은 base 의
    #   상위 8 비트를 버리므로(24 비트) 내려온 여섯째 바이트가 0 이어야 한다.
    #   ★LIDT 는 IF=0 아래에서만 — 난수 IDTR 위로 IRQ 가 오면 삼중 폴트다
    #   (리얼모드 tcpumem 은 인터럽트가 켜져 있다).  popf 가 IF 를 되돌린다.
    Form("lgdt_m",   "mem", "0F 01 /2",    asm="sgdt [bx+8]\nlgdt [bx]\nsgdt [bx+16]\nlgdt [bx+8]", undef=0),
    Form("lgdt32_m", "mem", "66 0F 01 /2", asm="sgdt [bx+8]\no32 lgdt [bx]\nsgdt [bx+16]\nlgdt [bx+8]", undef=0),
    Form("lidt_m",   "mem", "0F 01 /3",    asm="pushf\ncli\nsidt [bx+8]\nlidt [bx]\nsidt [bx+16]\nlidt [bx+8]\npopf", undef=0),
    Form("lidt32_m", "mem", "66 0F 01 /3", asm="pushf\ncli\nsidt [bx+8]\no32 lidt [bx]\nsidt [bx+16]\nlidt [bx+8]\npopf", undef=0),
    # MOV r32,CRn (0F 20) — 읽기.  값을 메모리에 내려 32 비트 전부를 접는다.
    #   CR1/5+ 는 #UD 라 폼이 없다.
    Form("movcr0_m", "mem", "0F 20 /0", asm="mov eax,cr0\nmov [bx],eax", expect=[0x0F, 0x20, 0xC0, 0x66, 0x89, 0x07], undef=0),
    Form("movcr2_m", "mem", "0F 20 /2", asm="mov eax,cr2\nmov [bx],eax", expect=[0x0F, 0x20, 0xD0, 0x66, 0x89, 0x07], undef=0),
    Form("movcr3_m", "mem", "0F 20 /3", asm="mov eax,cr3\nmov [bx],eax", expect=[0x0F, 0x20, 0xD8, 0x66, 0x89, 0x07], undef=0),
    Form("movcr4_m", "mem", "0F 20 /4", asm="mov eax,cr4\nmov [bx],eax", expect=[0x0F, 0x20, 0xE0, 0x66, 0x89, 0x07], undef=0),
    # ★MOV CRn,r32 (0F 22) «쓰기» 의 성공 경로.  CR2 는 난수를 그대로,
    #   CR3 은 «같은 값»(TLB 비우기 관용구), CR0/CR4 는 무해한 비트 하나(AM · DE)를
    #   뒤집었다 되돌린다 — 되쓴 값을 읽어 메모리에 내려 관측한다.  CPL3/V86 의 #GP
    #   갈래는 tcpupriv/tcpuv86p 가 든다.
    Form("wrcr2_m", "mem", "0F 22 /2", mn="mov", undef=0,
         asm="mov cr2,ecx\nmov eax,cr2\nmov [bx],eax"),
    Form("wrcr3_m", "mem", "0F 22 /3", mn="mov", undef=0,
         asm="mov eax,cr3\nmov cr3,eax\nmov [bx],eax"),
    Form("wrcr0_m", "mem", "0F 22 /0 (AM 토글)", mn="mov", undef=0,
         asm="mov eax,cr0\nxor eax,0x40000\nmov cr0,eax\nmov ecx,cr0\nmov [bx],ecx\nxor eax,0x40000\nmov cr0,eax"),
    Form("wrcr4_m", "mem", "0F 22 /4 (DE 토글)", mn="mov", undef=0,
         asm="mov eax,cr4\nxor eax,8\nmov cr4,eax\nmov ecx,cr4\nmov [bx],ecx\nxor eax,8\nmov cr4,eax"),
    # ★RDMSR 의 성공 경로 (CPL0): 값이 결정적인 색인 둘 — IA32_APIC_BASE(0x1B)
    #   · IA32_BIOS_SIGN_ID(0x8B, 우리 P6 모델이 소유).  TSC(0x10)·RDTSC 는 값이 안 겹치므로
    #   폼이 없다 (그쪽 성공 경로는 부팅이 게이트).  CPL3/V86 의 #GP 는 tcpupriv/tcpuv86p.
    Form("rdmsr_apic_m", "mem", "0F 32 (0x1B)", mn="rdmsr", undef=0,
         asm="mov ecx,0x1b\nrdmsr\nmov [bx],eax\nmov [bx+4],edx"),
    Form("rdmsr_ucode_m", "mem", "0F 32 (0x8B)", mn="rdmsr", undef=0,
         asm="mov ecx,0x8b\nrdmsr\nmov [bx],eax\nmov [bx+4],edx"),
    # ★WRMSR: 같은 값 되쓰기 (0x8B BIOS_SIGN — msr_emu 의 저장 MSR, 쓰기 마스크 전부).  V86 은 #GP.
    Form("wrmsr_sign_m", "mem", "0F 30 (0x8B)", mn="wrmsr", undef=0,
         asm="mov ecx,0x8b\nrdmsr\nwrmsr\nmov [bx],eax"),
    # ★LMSW(같은 값 되싣기 — PE 가 붙기만 하는 규칙은 값이 안 바뀌어 안
    #   보이지만 겹 경로는 밟는다) · INVLPG(피연산자 역참조 없음).
    #   ★MOV DR 폼은 **여기 안 둔다** — 넣어 봤더니(DR0 난수 · DR6 되읽기 · DR7 읽기) 셋 다
    #   붉었다: DR0-3 은 HV 재생 레그가 그림자를 못 나르고
    #   (tcpudr.c 머리말의 그 유보), DR6/7 은 tcpudr 의 `dr6_rt`/`dr7_rt` 가 HEAD 부터 붉은
    #   마스크 갈림이다.  기본 목록 클래스를 아는 붉음으로 물들이지 않는다 — 그 축은 tcpudr.
    Form("lmsw_m",   "mem", "0F 01 /6", mn="lmsw", undef=0, asm="smsw ax\nlmsw ax\nsmsw [bx]"),
    Form("invlpg_m", "mem", "0F 01 /7", mn="invlpg", undef=0, asm="invlpg [bx]\nmov [bx],ax"),
    # --- 16-bit ModRM row completion (blind-spot round 2026-06-06) ---------
    # decode-table rows the original set missed: [bx+di](001) [bp+si](010)
    # [si](100) [di](101) [disp16](mod0 110) [bp]+d8/d16(mod1/2 110) + d16
    # variants.  The SI/DI-base forms are RE-SEEDED by the engine (tag-matched:
    # SI/DI point INTO scratch instead of being small indexes); [disp16] carries
    # the absolute scratch address via the RND_ABS16 per-case patch.  NOTE
    # [bp+si]/[bp]'s SS default is NOT observable in the tiny model (DS=SS) —
    # these verify the decode row, not the segment choice.
    Form("add_bxdi",   "mem", "03 /r [bx+di]",  asm="add ax,[bx+di]", expect=[0x03, 0x01], undef=0),
    Form("add_bpsi",   "mem", "03 /r [bp+si]",  asm="add ax,[bp+si]", expect=[0x03, 0x02], undef=0),
    Form("add_sibase", "mem", "03 /r [si]",     asm="add ax,[si]",    expect=[0x03, 0x04], undef=0),
    Form("add_dibase", "mem", "03 /r [di]",     asm="add ax,[di]",    expect=[0x03, 0x05], undef=0),
    Form("add_abs",    "mem", "03 /r [d16]",    asm="add ax,[0x1234]", expect=[0x03, 0x06, 0x34, 0x12], undef=0, rnd=2, rnd_kind="RND_ABS16"),
    Form("mov_abs_st", "mem", "89 /r [d16]",    raw=[0x89, 0x06, 0x34, 0x12], undef=0, rnd=2, rnd_kind="RND_ABS16"),  # ModRM form (nasm prefers A3)
    Form("mov_moffs_st", "mem", "A3 d16",       asm="mov [0x1234],ax", expect=[0xA3, 0x34, 0x12], undef=0, rnd=2, rnd_kind="RND_ABS16"),
    Form("mov_moffs_ld", "mem", "A1 d16",       asm="mov ax,[0x1234]", expect=[0xA1, 0x34, 0x12], undef=0, rnd=2, rnd_kind="RND_ABS16"),
    Form("add_bpd8",   "mem", "03 /r [bp]+d8",  asm="add ax,[bp+4]",   expect=[0x03, 0x46, 0x04], undef=0, rnd=1, rnd_kind="RND_MEMOFF"),
    Form("add_bpd16",  "mem", "03 /r [bp]+d16", asm="add ax,[bp+0x100]", expect=[0x03, 0x86, 0x00, 0x01], undef=0, rnd=2, rnd_kind="RND_MEMOFF"),
    Form("add_bxd16",  "mem", "03 /r [bx]+d16", asm="add ax,[bx+0x100]", expect=[0x03, 0x87, 0x00, 0x01], undef=0, rnd=2, rnd_kind="RND_MEMOFF"),
    # --- 66-prefix dword operands on memory (4-byte ModRM access path) -----
    Form("add32_mr",   "mem", "66 01 /r", asm="add [bx],eax",     expect=[0x66, 0x01, 0x07], osz=32, undef=0),
    Form("add32_rm",   "mem", "66 03 /r", asm="add eax,[bx]",     expect=[0x66, 0x03, 0x07], osz=32, undef=0),
    Form("mov32_mr",   "mem", "66 89 /r", asm="mov [bx],eax",     expect=[0x66, 0x89, 0x07], osz=32, undef=0),
    Form("mov32_rm",   "mem", "66 8B /r", asm="mov eax,[bx]",     expect=[0x66, 0x8B, 0x07], osz=32, undef=0),
    Form("inc32_m",    "mem", "66 FF /0", asm="inc dword [bx]",   expect=[0x66, 0xFF, 0x07], osz=32, undef=0),
    Form("not32_m",    "mem", "66 F7 /2", asm="not dword [bx]",   expect=[0x66, 0xF7, 0x17], osz=32, undef=0),
    Form("shlcl32_m",  "mem", "66 D3 /4", asm="shl dword [bx],cl", expect=[0x66, 0xD3, 0x27], osz=32, undef=SHF_UNDEF),
    # BT/BTS/BTR/BTC [mem], reg — bit offset in a REGISTER is NOT masked: it is a
    # signed value that byte-addresses OUTSIDE the operand (byte_disp =
    # (off & ~(bits-1))/8, idx = off & (bits-1)).  The mem-engine's fix_form_seed
    # bounds CX/ECX to [-64,127] for these so byte_disp picks an adjacent word
    # up/down inside the scratch window (no wild fault / no COM corruption) while
    # still crossing the operand boundary the reg+reg forms never reach.
    Form("bt_mr16",  "mem", "0F A3 /r", asm="bt  [bx],cx", expect=[0x0F, 0xA3, 0x0F], undef=BT_UNDEF),
    Form("bts_mr16", "mem", "0F AB /r", asm="bts [bx],cx", expect=[0x0F, 0xAB, 0x0F], undef=BT_UNDEF),
    Form("btr_mr16", "mem", "0F B3 /r", asm="btr [bx],cx", expect=[0x0F, 0xB3, 0x0F], undef=BT_UNDEF),
    Form("btc_mr16", "mem", "0F BB /r", asm="btc [bx],cx", expect=[0x0F, 0xBB, 0x0F], undef=BT_UNDEF),
    Form("bts_mr32", "mem", "66 0F AB /r", asm="bts [bx],ecx", expect=[0x66, 0x0F, 0xAB, 0x0F], osz=32, undef=BT_UNDEF),
    # BT/BTS/BTR/BTC [mem], imm8 — ★the immediate form is the OTHER half: the bit
    # number IS masked to the operand size, so the address does NOT move.  That
    # asymmetry is the whole reason the two mem forms are different shapes; with
    # only the reg form in the table, a lowering that moved the address in BOTH
    # (or in neither) would go unseen.  rnd=1 sweeps the immediate.
    Form("bt_mi16",  "mem", "0F BA /4 ib", asm="bt  word [bx],5", expect=[0x0F, 0xBA, 0x27, 0x05], undef=BT_UNDEF, rnd=1),
    Form("bts_mi16", "mem", "0F BA /5 ib", asm="bts word [bx],5", expect=[0x0F, 0xBA, 0x2F, 0x05], undef=BT_UNDEF, rnd=1),
    Form("btr_mi16", "mem", "0F BA /6 ib", asm="btr word [bx],5", expect=[0x0F, 0xBA, 0x37, 0x05], undef=BT_UNDEF, rnd=1),
    Form("btc_mi16", "mem", "0F BA /7 ib", asm="btc word [bx],5", expect=[0x0F, 0xBA, 0x3F, 0x05], undef=BT_UNDEF, rnd=1),
    Form("btc_mi32", "mem", "66 0F BA /7 ib", asm="btc dword [bx],17",
         expect=[0x66, 0x0F, 0xBA, 0x3F, 0x11], osz=32, undef=BT_UNDEF, rnd=1),

    # ===== CLS_STR (tcpustr.com): string operations =====
    # The str engine anchors SI/DI mid-region in scratch (so DF=1 backward
    # movement also stays inside), sets CX (REP count, directed 0/1/8 + random)
    # and sweeps DF through the input flags; folds EAX/SI/DI/CX/flags + scratch.
    # movs/stos/lods change no flags; cmps/scas set them (undef=0).
    Form("movsb", "str", "A4", asm="movsb", expect=[0xA4], undef=0),
    Form("movsw", "str", "A5", asm="movsw", expect=[0xA5], undef=0),
    Form("stosb", "str", "AA", asm="stosb", expect=[0xAA], undef=0),
    Form("stosw", "str", "AB", asm="stosw", expect=[0xAB], undef=0),
    Form("lodsb", "str", "AC", asm="lodsb", expect=[0xAC], undef=0),
    Form("lodsw", "str", "AD", asm="lodsw", expect=[0xAD], undef=0),
    Form("cmpsb", "str", "A6", asm="cmpsb", expect=[0xA6], undef=0),
    Form("cmpsw", "str", "A7", asm="cmpsw", expect=[0xA7], undef=0),
    Form("scasb", "str", "AE", asm="scasb", expect=[0xAE], undef=0),
    Form("scasw", "str", "AF", asm="scasw", expect=[0xAF], undef=0),
    # REP / REPE / REPNE (count from CX; exercises the repeat + ZF-termination)
    Form("rep_movsb",   "str", "F3 A4", asm="rep movsb",   expect=[0xF3, 0xA4], undef=0),
    Form("rep_movsw",   "str", "F3 A5", asm="rep movsw",   expect=[0xF3, 0xA5], undef=0),
    Form("rep_stosb",   "str", "F3 AA", asm="rep stosb",   expect=[0xF3, 0xAA], undef=0),
    Form("rep_stosw",   "str", "F3 AB", asm="rep stosw",   expect=[0xF3, 0xAB], undef=0),
    Form("rep_lodsw",   "str", "F3 AD", asm="rep lodsw",   expect=[0xF3, 0xAD], undef=0),
    Form("repe_cmpsw",  "str", "F3 A7", asm="repe cmpsw",  expect=[0xF3, 0xA7], undef=0),
    Form("repne_cmpsw", "str", "F2 A7", asm="repne cmpsw", expect=[0xF2, 0xA7], undef=0),
    Form("repe_scasw",  "str", "F3 AF", asm="repe scasw",  expect=[0xF3, 0xAF], undef=0),
    Form("repne_scasw", "str", "F2 AF", asm="repne scasw", expect=[0xF2, 0xAF], undef=0),
    # 32-bit (dword) string ops (EAX is the element; SI/DI advance by 4)
    Form("movsd", "str", "66 A5", asm="movsd", expect=[0x66, 0xA5], undef=0),
    Form("stosd", "str", "66 AB", asm="stosd", expect=[0x66, 0xAB], undef=0),
    Form("lodsd", "str", "66 AD", asm="lodsd", expect=[0x66, 0xAD], undef=0),
    Form("cmpsd", "str", "66 A7", asm="cmpsd", expect=[0x66, 0xA7], undef=0),
    Form("scasd", "str", "66 AF", asm="scasd", expect=[0x66, 0xAF], undef=0),
    Form("rep_movsd",   "str", "F3 66 A5", asm="rep movsd",   expect=[0xF3, 0x66, 0xA5], undef=0),
    Form("rep_stosd",   "str", "F3 66 AB", asm="rep stosd",   expect=[0xF3, 0x66, 0xAB], undef=0),
    Form("repe_cmpsd",  "str", "F3 66 A7", asm="repe cmpsd",  expect=[0xF3, 0x66, 0xA7], undef=0),
    Form("repne_scasd", "str", "F2 66 AF", asm="repne scasd", expect=[0xF2, 0x66, 0xAF], undef=0),
    # Segment override on the SI source.  The engine prologue sets FS = DS-1
    # (base 16 bytes lower), so an ignored/mis-routed override CHANGES the bytes
    # read — observable in the checksum/diff.  ES:DI (the dest) is architecturally
    # non-overridable, so only SI-side ops qualify (MOVS/LODS/CMPS).
    Form("fs_movsb",     "str", "64 A4",       asm="fs movsb",      expect=[0x64, 0xA4],             undef=0),
    Form("fs_lodsw",     "str", "64 AD",       asm="fs lodsw",      expect=[0x64, 0xAD],             undef=0),
    Form("fs_cmpsw",     "str", "64 A7",       asm="fs cmpsw",      expect=[0x64, 0xA7],             undef=0),
    Form("fs_rep_movsd", "str", "F3 64 66 A5", asm="fs rep movsd",  expect=[0xF3, 0x64, 0x66, 0xA5], undef=0),
    # 67-prefix (32-bit address size): ESI/EDI/ECX drive the movement.  The
    # engine zeroes the upper register halves (mov esi/edi,imm32 + xor ecx,ecx)
    # so the linear addresses stay inside scratch.
    Form("a32_movsb",       "str", "67 A4",       asm="a32 movsb",       expect=[0x67, 0xA4],             undef=0),
    Form("a32_lodsd",       "str", "66 67 AD",    asm="a32 lodsd",       expect=[0x66, 0x67, 0xAD],       undef=0),
    Form("a32_rep_stosw",   "str", "F3 67 AB",    asm="a32 rep stosw",   expect=[0xF3, 0x67, 0xAB],       undef=0),
    Form("a32_repe_cmpsw",  "str", "F3 67 A7",    asm="a32 repe cmpsw",  expect=[0xF3, 0x67, 0xA7],       undef=0),
    Form("a32_repne_scasd", "str", "F2 66 67 AF", asm="a32 repne scasd", expect=[0xF2, 0x66, 0x67, 0xAF], undef=0),

    # ===== CLS_A32 (tcpua32.com): 32-bit addressing (67 ModRM/SIB) =====
    # Unreal-mode engine: a one-time PE round-trip leaves DS/ES with 4GB cached
    # limits (FS with base 0xFFFFFFF0 = a -16 linear shift, so the fs: form is
    # observable), then the seeds INVERSE-SOLVE the base register from the
    # form's (index, scale, disp) so the EA always lands in a 32-byte window at
    # linear 8MB — full mod-2^32 EA arithmetic (wrap-around via the wild disp32
    # constants and the solved bases) with zero spurious faults.
    # ★ ORDER CONTRACT: tcpua32.c's g_a32m[] meta table is index-aligned with
    # these forms — append only, and update both together.
    Form("a32m_ebx",      "a32", "67 8B /r",      asm="mov ax,[ebx]",                  expect=[0x67, 0x8B, 0x03], undef=0),
    Form("a32m_ebx_st",   "a32", "67 89 /r",      asm="mov [ebx],ax",                  expect=[0x67, 0x89, 0x03], undef=0),
    Form("a32m_ebx32",    "a32", "66 67 8B /r",   asm="mov eax,[ebx]",                 expect=None, undef=0),
    Form("a32m_ebx32_st", "a32", "66 67 89 /r",   asm="mov [ebx],eax",                 expect=None, undef=0),
    Form("a32m_add",      "a32", "67 01 /r",      asm="add [ebx],ax",                  expect=[0x67, 0x01, 0x03], undef=0),
    Form("a32m_add32",    "a32", "66 67 03 /r",   asm="add eax,[ebx]",                 expect=None, undef=0),
    Form("a32m_ecx_d8",   "a32", "67 8B /r d8",   asm="mov dx,[ecx+0x40]",             expect=[0x67, 0x8B, 0x51, 0x40], undef=0),
    Form("a32m_edi_d32",  "a32", "67 8B /r d32",  asm="mov ax,[edi+0x12345678]",       expect=None, undef=0),
    Form("a32m_esi",      "a32", "67 8B /r",      asm="mov bx,[esi]",                  expect=[0x67, 0x8B, 0x1E], undef=0),
    Form("a32m_bi",       "a32", "67 SIB s1",     asm="mov ax,[ebx+esi]",              expect=None, undef=0),
    Form("a32m_bi2",      "a32", "67 SIB s2",     asm="mov ax,[ebx+esi*2]",            expect=None, undef=0),
    Form("a32m_bi4",      "a32", "67 SIB s4",     asm="mov ax,[ecx+edi*4]",            expect=None, undef=0),
    Form("a32m_bi8",      "a32", "67 SIB s8",     asm="mov ax,[edx+esi*8]",            expect=None, undef=0),
    Form("a32m_sib_d8",   "a32", "67 SIB d8",     asm="mov ax,[ebx+esi*4+0x40]",       expect=None, undef=0),
    Form("a32m_sib_d32",  "a32", "67 SIB d32",    asm="mov ax,[ebx+esi*2+0x12345678]", expect=None, undef=0),
    Form("a32m_idx",      "a32", "67 SIB nobase", asm="mov ax,[esi*4+0x00800000]",     expect=None, undef=0),
    # mov ax,[ebx+0x40] forced through SIB with index=100 (none) — nasm won't
    # emit the redundant-SIB encoding, so raw bytes.
    Form("a32m_noidx",    "a32", "67 SIB noidx",  raw=[0x67, 0x8B, 0x44, 0x23, 0x40], undef=0),
    Form("a32m_ebp_lo",   "a32", "67 EBP d8",     asm="mov ax,[ebp+0x40]",             expect=[0x67, 0x8B, 0x45, 0x40], undef=0),
    # mov cx,[esp] — SIB base=ESP row; reads the live stack (return address:
    # deterministic, same binary in both legs).
    Form("a32m_esp",      "a32", "67 SIB ESP",    raw=[0x67, 0x8B, 0x0C, 0x24], undef=0),
    Form("a32m_ebp_ds",   "a32", "3E 67 EBP d8",  asm="mov ax,[ds:ebp+0x40]",          expect=None, undef=0),
    # SIB base=EBP (mod1) + ds: — raw (nasm prefers the no-SIB encoding).
    Form("a32m_ebp_sib",  "a32", "3E 67 SIB EBP", raw=[0x3E, 0x67, 0x8B, 0x44, 0x25, 0x40], undef=0),
    Form("a32m_fs",       "a32", "64 67 8B /r",   asm="mov ax,[fs:ebx]",               expect=None, undef=0),
    # ★XLAT 의 32 비트 주소 폼 (`67 D7`: AL = [EBX + AL]).  16 비트 폼은
    #   mem 표에 있다.
    Form("a32_xlat",      "a32", "67 D7",         asm="and al,0x1f\na32 xlat",         expect=[0x24, 0x1F, 0x67, 0xD7], undef=0),
    Form("a32m_moffs_st", "a32", "67 A3",         asm="mov [dword 0x900000],ax",       expect=None, undef=0),
]

# ===== CLS_CTL (tcpuctl.com): control-flow structured snippets =====
# Each form is a position-independent snippet (relative transfers only) that
# leaves a marker in AX: a Jcc writes 0x2222 (taken) / 0x1111 (not taken); an
# unconditional JMP / CALL writes 0x1234 / 0x2222 only if it reached the target.
# (Indirect and far transfers, which need absolute targets, are a later batch.)
_JCC = ["jo", "jno", "jb", "jnb", "jz", "jnz", "jbe", "jnbe",
        "js", "jns", "jp", "jnp", "jl", "jnl", "jle", "jnle"]
for _cc in _JCC:
    CATALOG.append(Form(_cc, "ctl", "Jcc rel8 (7x)",
        asm="%s t\nmov ax, 0x1111\njmp d\nt:\nmov ax, 0x2222\nd:" % _cc))
CATALOG += [
    Form("jmp_rel8",  "ctl", "EB rel8",       asm="jmp short l\nmov ax, 0xdead\nl:\nmov ax, 0x1234"),
    Form("jmp_rel16", "ctl", "E9 rel16",      asm="jmp near l\nmov ax, 0xdead\nl:\nmov ax, 0x1234"),
    Form("call_ret",  "ctl", "E8 rel16 + C3", asm="call sub\njmp d\nsub:\nmov ax, 0x2222\nret\nd:"),
    # LOOP / JCXZ family (count set inside the snippet; AX = iteration result)
    Form("loop",    "ctl", "E2 rel8",    mn="loop",   asm="mov cx, 5\nl:\ninc ax\nloop l"),
    Form("loope",   "ctl", "E1 rel8",    mn="loope",  asm="mov cx, 5\nl:\ninc ax\ncmp bx, bx\nloope l"),
    Form("loopne",  "ctl", "E0 rel8",    mn="loopne", asm="mov cx, 5\nl:\ninc ax\nor ax, ax\nloopne l"),
    Form("jcxz_t",  "ctl", "E3 rel8",    mn="jcxz",   asm="mov cx, 0\njcxz t\nmov ax, 0x1111\njmp d\nt:\nmov ax, 0x2222\nd:"),
    Form("jcxz_nt", "ctl", "E3 rel8",    mn="jcxz",   asm="mov cx, 3\njcxz t\nmov ax, 0x1111\njmp d\nt:\nmov ax, 0x2222\nd:"),
    Form("jecxz_t", "ctl", "67 E3 rel8", mn="jecxz",  asm="mov ecx, 0\njecxz t\nmov ax, 0x1111\njmp d\nt:\nmov ax, 0x2222\nd:"),
    # --- blind-spot round (2026-06-06): rel16 Jcc, RET imm16, indirect/far ---
    # Jcc rel16 (0F 8x) is a DEDICATED decoder path; the condition matrix is
    # already covered by the rel8 set, so three representative conditions
    # suffice for the encoding row.
    Form("jz16",  "ctl", "0F 84 rel16", mn="jz",  asm="jz near t\nmov ax, 0x1111\njmp d\nt:\nmov ax, 0x2222\nd:"),
    Form("jb16",  "ctl", "0F 82 rel16", mn="jb",  asm="jb near t\nmov ax, 0x1111\njmp d\nt:\nmov ax, 0x2222\nd:"),
    Form("jle16", "ctl", "0F 8E rel16", mn="jle", asm="jle near t\nmov ax, 0x1111\njmp d\nt:\nmov ax, 0x2222\nd:"),
    Form("jecxz_nt", "ctl", "67 E3 rel8", mn="jecxz", asm="mov ecx, 1\njecxz t\nmov ax, 0x1111\njmp d\nt:\nmov ax, 0x2222\nd:"),
    Form("ret_imm", "ctl", "C2 iw", mn="ret",
         asm="push ax\npush ax\ncall fn\njmp d\nfn:\nmov ax, 0x1234\nret 4\nd:"),
    # ★RET imm16 · LOOPE/LOOPNE 의 나머지 갈래.  위 셋만으로는 성기다: `ret_imm` 은 16 비트 폼뿐(o32 = 4 바이트 팝 + imm)이고, `loope`/
    #   `loopne` 는 카운트로만 끝난다.  아래가 ZF 로 끝나는 갈래 · 시드 플래그의 ZF 를
    #   «직접» 먹는 갈래 · a32 카운터 · o32 taken 폭 · a16 이 ECX 상위를 보존하는가를 든다.
    # ★`call dword fn` — `o32 call fn` 이라 적으면 nasm 이 `66 E8 rel16` 을 내고(접두사만
    #   붙는다) 실리콘은 rel32 로 읽어 날아간다 — 첫 판의 **골든(HV) 레그**가 거기서 얼었다.
    Form("ret_imm32", "ctl", "66 C2 iw", mn="ret",
         asm="push eax\npush eax\ncall dword fn\njmp d\nfn:\nmov ax, 0x1234\no32 ret 8\nd:",
         asm32="push ax\npush ax\ncall word fn\njmp d\nfn:\nmov ax, 0x1234\no16 ret 4\nd:"),
    # 시드 플래그의 ZF 가 «곧» 술어다 (MOV 는 플래그를 안 건드린다): ZF=1 이면 5 회 → AX=0,
    # ZF=0 이면 1 회 → AX=4.  LOOPNE 는 그 반대.
    Form("loope_flag",  "ctl", "E1 rel8 (ZF=시드)", mn="loope",  asm="mov cx, 5\nl:\nloope l\nmov ax, cx"),
    Form("loopne_flag", "ctl", "E0 rel8 (ZF=시드)", mn="loopne", asm="mov cx, 5\nl:\nloopne l\nmov ax, cx"),
    # 본문이 ZF 를 바꿔 «ZF 로» 끝난다 — 남은 카운트를 AH 에 접는다.
    Form("loope_zx",  "ctl", "E1 rel8 (ZF 로 종료)", mn="loope",
         asm="mov cx, 5\nl:\ninc ax\ntest al, 6\nloope l\nmov ah, cl"),
    Form("loopne_zx", "ctl", "E0 rel8 (ZF 로 종료)", mn="loopne",
         asm="mov cx, 5\nl:\ninc ax\ncmp al, 3\nloopne l\nmov ah, cl"),
    # a32 카운터(67 E1/E0) · o32 taken 폭(66 E1) · a16 이 ECX[31:16] 을 보존하는가.
    Form("loope_a32",  "ctl", "67 E1 rel8", mn="loope",  asm="mov ecx, 5\nl:\na32 loope l\nmov ax, cx"),
    Form("loopne_a32", "ctl", "67 E0 rel8", mn="loopne", asm="mov ecx, 5\nl:\na32 loopne l\nmov ax, cx"),
    Form("loope_o32",  "ctl", "66 E1 rel8", mn="loope",  asm="mov cx, 5\nl:\no32 loope l\nmov ax, cx"),
    Form("loope_hi",   "ctl", "E1 rel8 (ECX 상위 보존)", mn="loope",
         asm="mov ecx, 0x00010005\nl:\nloope l\nmov ax, cx\nshr ecx, 16\nadd ax, cx"),
    # ★PM 전용 일곱의 **리얼모드 #UD** (축 7 의 리얼 팔).  IVT 로
    #   전달된다 — 이 엔진의 #UD 훅(vec 6)이 그것을 잡는다.  AX 는 폴트 뒤 그대로여야
    #   한다 (마커 0x1111 이 살아 있어야 한다).
    Form("lar_ud",  "ctl", "0F 02 (리얼 #UD)", mn="lar",  asm="mov ax, 0x1111\nlar ax, bx"),
    Form("lsl_ud",  "ctl", "0F 03 (리얼 #UD)", mn="lsl",  asm="mov ax, 0x1111\nlsl ax, bx"),
    Form("verr_ud", "ctl", "0F 00 /4 (리얼 #UD)", mn="verr", asm="mov ax, 0x1111\nverr bx"),
    Form("verw_ud", "ctl", "0F 00 /5 (리얼 #UD)", mn="verw", asm="mov ax, 0x1111\nverw bx"),
    Form("arpl_ud", "ctl", "63 (리얼 #UD)",    mn="arpl", asm="mov ax, 0x1111\narpl bx, ax"),
    Form("lldt_ud", "ctl", "0F 00 /2 (리얼 #UD)", mn="lldt", asm="mov ax, 0x1111\nlldt bx"),
    Form("ltr_ud",  "ctl", "0F 00 /3 (리얼 #UD)", mn="ltr",  asm="mov ax, 0x1111\nltr bx"),
    # ★MOV CS, r/m16 (8E /1) 은 모드 넷 다 #UD (nasm 이 거절하므로 바이트로).
    Form("mov_cs_ud", "ctl", "8E /1 (#UD)", mn="mov", asm="mov ax, 0x1111\ndb 0x8E, 0xC8"),
    # ★INT n (CD ib): 벡터 5 는 엔진이 폴트 핸들러를 심어 둔 자리(#BR) — 리얼은 IVT, PM 은 게이트,
    #   V86 은 IOPL 3 이라 IVT 로 간다.  `flow_int_p` 의 네 모드 (w=4 는 c32 드라이버).
    Form("int5_sw", "ctl", "CD 05", mn="int", asm="mov ax, 0x1111\nint 5"),
    # ★RSM (0F AA) 은 SMM 밖에선 모드 넷 다 #UD (실기·KVM 같다).
    Form("rsm_ud", "ctl", "0F AA (#UD)", mn="rsm", asm="mov ax, 0x1111\nrsm"),
    # Indirect/far transfers need ABSOLUTE targets, which a static snippet
    # can't carry — so each snippet computes its own address at runtime
    # (call/pop), derives the target, and (for the mem/far forms) stores it
    # into an in-snippet slot.  Position-independent, generator-static.
    # ★★CS.D=1 쌍(`asm32=`): `call l0` 이 32 비트에선 EIP 넷을 밀고 `pop ax` 는 둘만
    #   걷어 스택이 어긋난다 — 자기주소 계산은 `pop eax` 로, 슬롯은 `dd`, 되돌림은 그 폭의
    #   ret 로.  «접두사 낀 폼» 은 뒤집힌다: 16 에서 `66 FF /4 ecx` 였던 것이 32 에선
    #   `jmp cx`(66 FF E1) — 그 자리의 twin 은 반대 폭을 든다.
    Form("jmp_ind_reg", "ctl", "FF /4 reg", mn="jmp",
         asm="call l0\nl0:\npop ax\nadd ax, t - l0\njmp ax\nmov ax, 0xdead\nt:\nmov ax, 0x1234",
         asm32="call l0\nl0:\npop eax\nadd eax, t - l0\njmp eax\nmov ax, 0xdead\nt:\nmov ax, 0x1234"),
    Form("jmp_ind_mem", "ctl", "FF /4 mem", mn="jmp",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, s - l0\nadd ax, t - l0\nmov [bx], ax\n"
             "jmp [bx]\nmov ax, 0xdead\nt:\nmov ax, 0x1234\njmp d\ns:\ndw 0\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, s - l0\nadd eax, t - l0\nmov [ebx], eax\n"
               "jmp [ebx]\nmov ax, 0xdead\nt:\nmov ax, 0x1234\njmp d\ns:\ndd 0\nd:"),
    Form("call_ind_reg", "ctl", "FF /2 reg", mn="call",
         asm="call l0\nl0:\npop ax\nadd ax, fn - l0\ncall ax\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\nret\nd:",
         asm32="call l0\nl0:\npop eax\nadd eax, fn - l0\ncall eax\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\nret\nd:"),
    Form("call_ind_mem", "ctl", "FF /2 mem", mn="call",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, s - l0\nadd ax, fn - l0\nmov [bx], ax\n"
             "call [bx]\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\nret\ns:\ndw 0\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, s - l0\nadd eax, fn - l0\nmov [ebx], eax\n"
               "call [ebx]\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\nret\ns:\ndd 0\nd:"),
    # 66-prefixed 32-bit-operand indirect register CALL/JMP in a 16-bit segment
    # (66 FF D1 / 66 FF E1) — the EXACT form JEMMEX's V86 monitor dispatches with
    # (`call ecx`/`jmp ecx` after a `movzx ecx,bx`).  Exercises the near-indirect
    # emit's op-size vs CS.D split: target read width = ECX (4), rip write = 16-bit.
    # call ecx pushes a 32-bit return → the callee must `o32 ret` (66 C3) to match.
    Form("jmp_ind_ecx", "ctl", "66 FF /4 ecx", mn="jmp",
         asm="call l0\nl0:\npop ax\nmovzx ecx, ax\nadd ecx, t - l0\njmp ecx\nmov ax, 0xdead\nt:\nmov ax, 0x1234",
         asm32="call l0\nl0:\npop eax\nmov ecx, eax\nadd ecx, t - l0\njmp cx\nmov ax, 0xdead\nt:\nmov ax, 0x1234"),
    Form("call_ind_ecx", "ctl", "66 FF /2 ecx", mn="call",
         asm="call l0\nl0:\npop ax\nmovzx ecx, ax\nadd ecx, fn - l0\ncall ecx\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\no32 ret\nd:",
         asm32="call l0\nl0:\npop eax\nmov ecx, eax\nadd ecx, fn - l0\ncall cx\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\no16 ret\nd:"),
    # ★★16비트 간접 분기 — **EAX 상위를 일부러 더럽힌다**.
    # SDM `JMP r/m16` 은 «tempEIP ← r/m16; EIP ← tempEIP AND 0000FFFFH» 다.
    # 상위를 안 지우면 직전 연산이 남긴 값이 EIP 로 새어 나간다 — 실측된 결함이다
    # (Win95 DIBENG 의 16비트 점프 테이블, jit.c §「movzx eax, ax」의 그 주석).
    # ★기존 jmp_ind_reg/call_ind_reg 는 이것을 **못 본다**: 상위가 우연히 0 이면
    #   자르든 안 자르든 같은 값이라, 자름을 없앤 변종이 통과했다.
    Form("jmp_ind_hi", "ctl", "FF /4 reg (EAX 상위 오염)", mn="jmp",
         asm="call l0\nl0:\npop ax\nadd ax, t - l0\nmov ecx, 0xffff0000\n"
             "or eax, ecx\njmp ax\nmov ax, 0xdead\nt:\nmov ax, 0x1234",
         asm32="call l0\nl0:\npop eax\nadd eax, t - l0\nmov ecx, 0xffff0000\n"
               "or eax, ecx\njmp ax\nmov ax, 0xdead\nt:\nmov ax, 0x1234"),
    Form("call_ind_hi", "ctl", "FF /2 reg (EAX 상위 오염)", mn="call",
         asm="call l0\nl0:\npop ax\nadd ax, fn - l0\nmov ecx, 0xffff0000\n"
             "or eax, ecx\ncall ax\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\nret\nd:",
         asm32="call l0\nl0:\npop eax\nadd eax, fn - l0\nmov ecx, 0xffff0000\n"
               "or eax, ecx\ncall ax\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\no16 ret\nd:"),
    Form("jmpf_ind", "ctl", "FF /5 m16:16", mn="jmp",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, s - l0\nadd ax, t - l0\nmov [bx], ax\n"
             "mov [bx+2], cs\njmp far [bx]\nmov ax, 0xdead\nt:\nmov ax, 0x1234\njmp d\ns:\ndd 0\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, s - l0\nadd eax, t - l0\nmov [ebx], eax\n"
               "mov [ebx+4], cs\njmp far [ebx]\nmov ax, 0xdead\nt:\nmov ax, 0x1234\njmp d\ns:\ndd 0\ndw 0\nd:"),
    # ★RETF imm16 (CA) 와 그 «접두사 낀 폼» `o32 retf 2`(66 CA, 리얼 32 비트
    #   오퍼랜드 갈래).  마커 0x1234 위에 0x5555 를 얹고 프레임을 쌓아 돌아온 뒤 `pop ax`
    #   — 즉치가 적용됐으면 0x1234.  stk32 의 `s32_retf*_imm` 과 같은 모양 (리얼 팔).
    Form("retf_imm", "ctl", "CA iw", mn="ret",
         asm="push word 0x1234\npush word 0x5555\ncall l0\nl0:\npop ax\nadd ax, t - l0\n"
             "push cs\npush ax\nretf 2\nmov ax, 0xdead\nt:\npop ax",
         asm32="push word 0x1234\npush word 0x5555\ncall l0\nl0:\npop eax\nadd eax, t - l0\n"
               "push cs\npush eax\nretf 2\nmov ax, 0xdead\nt:\npop ax"),
    Form("retfd_imm", "ctl", "66 CA iw", mn="ret",
         asm="push word 0x1234\npush word 0x5555\ncall l0\nl0:\npop ax\nadd ax, t - l0\n"
             "push word 0\npush cs\npush word 0\npush ax\ndb 0x66, 0xCA, 0x02, 0x00\nmov ax, 0xdead\nt:\npop ax",
         asm32="push word 0x1234\npush word 0x5555\ncall l0\nl0:\npop eax\nadd eax, t - l0\n"
               "o16 push cs\npush ax\ndb 0x66, 0xCA, 0x02, 0x00\nmov ax, 0xdead\nt:\npop ax"),
    Form("callf_retf", "ctl", "FF /3 + CB", mn="call",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, s - l0\nadd ax, fn - l0\nmov [bx], ax\n"
             "mov [bx+2], cs\ncall far [bx]\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\nretf\ns:\ndd 0\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, s - l0\nadd eax, fn - l0\nmov [ebx], eax\n"
               "mov [ebx+4], cs\ncall far [ebx]\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\nretf\ns:\ndd 0\ndw 0\nd:"),
    # ★CS 접두사로 먼 포인터를 읽는 간접 far CALL/JMP (2026-09-29) — DS 를 0 으로 바꾼 채 부른다.  COM 안에서는
    #   CS = DS 라 `callf_retf` 는 «CS 로 읽어야 할 것을 DS 로 읽는» 결함을 못 문다 (MS-DOS IO.SYS 의
    #   `call far cs:[…]` 에서 부팅이 멈춘 결함이 그것이었다 — §far-rm 간접 폼).
    Form("callf_cs", "ctl", "2E FF /3 (DS=0)", mn="call",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, s - l0\nadd ax, fn - l0\nmov [bx], ax\n"
             "mov [bx+2], cs\npush ds\npush word 0\npop ds\ncall far [cs:bx]\npop ds\njmp d\nmov ax, 0xdead\n"
             "fn:\nmov ax, 0x1234\nretf\ns:\ndd 0\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, s - l0\nadd eax, fn - l0\nmov [ebx], eax\n"
               "mov [ebx+4], cs\npush ds\npush dword 0\npop ds\ncall far [cs:ebx]\npop ds\njmp d\nmov ax, 0xdead\n"
               "fn:\nmov ax, 0x1234\nretf\ns:\ndd 0\ndw 0\nd:"),
    # ★IRET 폼은 부르기 전에 «지금» NT 를 끈다 — PM 의 IRET 은 현재 NT=1 이면 태스크 복귀다 (하니스의 무작위 판이 NT 를 켠다).
    Form("callf_cs_iret", "ctl", "9C · 2E FF /3 → IRET (INT 흉내)", mn="call",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, s - l0\nadd ax, fn - l0\nmov [bx], ax\n"
             "mov [bx+2], cs\npush ds\npush word 0\npop ds\npushf\npop cx\nand ch, 0xBF\npush cx\npopf\npushf\ncall far [cs:bx]\npop ds\njmp d\nmov ax, 0xdead\n"
             "fn:\nmov ax, 0x1234\niret\ns:\ndd 0\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, s - l0\nadd eax, fn - l0\nmov [ebx], eax\n"
               "mov [ebx+4], cs\npush ds\npush dword 0\npop ds\npushfd\npop ecx\nand ch, 0xBF\npush ecx\npopfd\npushfd\ncall far [cs:ebx]\npop ds\njmp d\nmov ax, 0xdead\n"
               "fn:\nmov ax, 0x1234\niretd\ns:\ndd 0\ndw 0\nd:"),
    Form("callf_csabs", "ctl", "9C · 2E FF 1E disp16 → IRET (IO.SYS 의 INT 흉내)", mn="call",
         asm="call l0\nl0:\npop ax\nadd ax, fn - l0\nmov [0x80], ax\nmov [0x82], cs\n"
             "push ds\npush word 0\npop ds\npushf\npop cx\nand ch, 0xBF\npush cx\npopf\npushf\ncall far [cs:0x80]\npop ds\njmp d\nmov ax, 0xdead\n"
             "fn:\nmov ax, 0x1234\niret\nd:",
         asm32="call l0\nl0:\npop eax\nadd eax, fn - l0\nmov [0x80], eax\nmov [0x84], cs\n"
               "push ds\npush dword 0\npop ds\npushfd\npop ecx\nand ch, 0xBF\npush ecx\npopfd\npushfd\ncall far [cs:0x80]\npop ds\njmp d\nmov ax, 0xdead\n"
               "fn:\nmov ax, 0x1234\niretd\nd:"),
    # ★IO.SYS 8E30:057C 그대로 (2026-09-29, 예산 이분이 짚은 명령) — MOV SS 그림자 → STI 그림자 → 그 그림자 명령이
    #   간접 far CALL (블록의 마지막).  §far-rm 이 여기서 fall-through 로 빠져 MS-DOS 부팅이 멈췄다.
    Form("callf_shadow", "ctl", "FA · 8E D0 · 89 E4 · FB · 2E FF 1E (그림자 사슬 끝의 far CALL)", mn="call",
         asm="call l0\nl0:\npop ax\nadd ax, fn - l0\nmov [0x80], ax\nmov [0x82], cs\n"
             "pushf\ncli\nmov ax, ss\nmov ss, ax\nmov sp, sp\nsti\ncall far [cs:0x80]\npopf\njmp d\nmov ax, 0xdead\n"
             "fn:\nmov ax, 0x1234\nretf\nd:",
         asm32="call l0\nl0:\npop eax\nadd eax, fn - l0\nmov [0x80], eax\nmov [0x84], cs\n"
               "pushfd\ncli\nmov ax, ss\nmov ss, ax\nmov esp, esp\nsti\ncall far [cs:0x80]\npopfd\njmp d\nmov ax, 0xdead\n"
               "fn:\nmov ax, 0x1234\nretf\nd:"),
    # ★그리고 스택이 «이 블록의 코드» 위다 (IO.SYS: `mov ss,cs ; mov sp,0580` — push 가 방금 돈 `cli ; mov ax,cs` 바이트를
    #   덮는다 = 자기 블록 SMC).  push 의 SMC bail 이 명령 중간에서 «이 명령까지 커밋» 하면 나머지(둘째 push·CS·IP)가 사라진다.
    Form("callf_stksmc", "ctl", "far CALL 의 push 가 자기 블록 코드를 덮는다", mn="call",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd ax, fn - l0\nmov [0x80], ax\nmov [0x82], cs\n"
             "add bx, blk - l0 + 4\nmov [0x84], sp\nmov eax, [ss:bx-4]\nmov [0x90], eax\n"
             "blk:\ncli\nmov ax, ss\nmov ss, ax\nmov sp, bx\nsti\ncall far [cs:0x80]\nmov sp, [0x84]\n"
             "mov edx, [0x90]\nmov [ss:bx-4], edx\njmp d\nmov ax, 0xdead\n"
             "fn:\nmov ax, 0x1234\nretf\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd eax, fn - l0\nmov [0x80], eax\nmov [0x84], cs\n"
               "add ebx, blk - l0 + 8\nmov [0x88], esp\nmov eax, [ss:ebx-8]\nmov [0x90], eax\nmov eax, [ss:ebx-4]\nmov [0x94], eax\n"
               "blk:\ncli\nmov ax, ss\nmov ss, ax\nmov esp, ebx\nsti\ncall far [cs:0x80]\nmov esp, [0x88]\n"
               "mov edx, [0x90]\nmov [ss:ebx-8], edx\nmov edx, [0x94]\nmov [ss:ebx-4], edx\njmp d\nmov ax, 0xdead\n"
               "fn:\nmov ax, 0x1234\nretf\nd:"),
    Form("jmpf_cs", "ctl", "2E FF /5 (DS=0)", mn="jmp",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, s - l0\nadd ax, t - l0\nmov [bx], ax\n"
             "mov [bx+2], cs\npush ds\npush word 0\npop ds\njmp far [cs:bx]\nmov ax, 0xdead\nt:\npop ds\n"
             "mov ax, 0x1234\njmp d\ns:\ndd 0\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, s - l0\nadd eax, t - l0\nmov [ebx], eax\n"
               "mov [ebx+4], cs\npush ds\npush dword 0\npop ds\njmp far [cs:ebx]\nmov ax, 0xdead\nt:\npop ds\n"
               "mov ax, 0x1234\njmp d\ns:\ndd 0\ndw 0\nd:"),
    # DIRECT far JMP/CALL (EA / 9A) carry the seg:off in the IMMEDIATE, which a
    # position-independent snippet can't know at assemble time.  So each snippet
    # self-patches the immediate (offset = target IP, selector = CS) and then
    # reaches the far instruction through an INDIRECT jmp (jmp ax) block-break.
    # The indirect break is essential for the JIT leg: the far block must be
    # translated only AFTER the patch stores run, so its baked immediate is the
    # live value, not the assemble-time zeros — and an indirect terminator stops
    # the front-end from statically folding the far block into the patch block.
    Form("jmpf_dir", "ctl", "EA ptr16:16", mn="jmp",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, eai - l0\nmov dx, ax\n"
             "add ax, t - l0\nmov [bx], ax\nmov [bx+2], cs\n"
             "mov ax, dx\nadd ax, nxt - l0\njmp ax\n"
             "nxt:\ndb 0xEA\neai:\ndw 0\ndw 0\nmov ax, 0xdead\nt:\nmov ax, 0x1234",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, eai - l0\nmov edx, eax\n"
               "add eax, t - l0\nmov [ebx], eax\nmov [ebx+4], cs\n"
               "mov eax, edx\nadd eax, nxt - l0\njmp eax\n"
               "nxt:\ndb 0xEA\neai:\ndd 0\ndw 0\nmov ax, 0xdead\nt:\nmov ax, 0x1234"),
    Form("callf_dir", "ctl", "9A ptr16:16 + CB", mn="call",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, eai - l0\nmov dx, ax\n"
             "add ax, fn - l0\nmov [bx], ax\nmov [bx+2], cs\n"
             "mov ax, dx\nadd ax, nxt - l0\njmp ax\n"
             "nxt:\ndb 0x9A\neai:\ndw 0\ndw 0\njmp d\nfn:\nmov ax, 0x1234\nretf\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, eai - l0\nmov edx, eax\n"
               "add eax, fn - l0\nmov [ebx], eax\nmov [ebx+4], cs\n"
               "mov eax, edx\nadd eax, nxt - l0\njmp eax\n"
               "nxt:\ndb 0x9A\neai:\ndd 0\ndw 0\njmp d\nfn:\nmov ax, 0x1234\nretf\nd:"),
    # ★리얼모드 far 의 **32 비트 폼**과 **접두사 낀 폼** — 위 16 비트 폼이 안 태우는
    #   셋: ptr16:32 직접(`66 EA`/`66 9A`, 즉치 48 비트) · m16:32 간접
    #   (`66 FF /5,/3`) · 세그먼트 접두사가 낀 ptr16:16(`26 EA`, ilen 6).  (Bochs
    #   `call_far32` 리얼 팔: push32 CS·EIP, EIP = disp32.)
    # ★CS.D=1 쌍: 여기 «66 낀 32 비트 폼» 은 32 비트 모드에선 «66 낀 **16 비트** 폼»
    #   (ptr16:16 · m16:16 · `66 CB` = o16 retf) 이 된다 — 그 반대 폭을 든다.
    Form("jmpf_dir32", "ctl", "66 EA ptr16:32", mn="jmp",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, eai - l0\nmov dx, ax\n"
             "add ax, t - l0\nmov [bx], ax\nmov word [bx+2], 0\nmov [bx+4], cs\n"
             "mov ax, dx\nadd ax, nxt - l0\njmp ax\n"
             "nxt:\ndb 0x66, 0xEA\neai:\ndd 0\ndw 0\nmov ax, 0xdead\nt:\nmov ax, 0x1234",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, eai - l0\nmov edx, eax\n"
               "add eax, t - l0\nmov [ebx], ax\nmov [ebx+2], cs\n"
               "mov eax, edx\nadd eax, nxt - l0\njmp eax\n"
               "nxt:\ndb 0x66, 0xEA\neai:\ndw 0\ndw 0\nmov ax, 0xdead\nt:\nmov ax, 0x1234"),
    Form("callf_dir32", "ctl", "66 9A ptr16:32 + 66 CB", mn="call",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, eai - l0\nmov dx, ax\n"
             "add ax, fn - l0\nmov [bx], ax\nmov word [bx+2], 0\nmov [bx+4], cs\n"
             "mov ax, dx\nadd ax, nxt - l0\njmp ax\n"
             "nxt:\ndb 0x66, 0x9A\neai:\ndd 0\ndw 0\njmp d\nfn:\nmov ax, 0x1234\ndb 0x66, 0xCB\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, eai - l0\nmov edx, eax\n"
               "add eax, fn - l0\nmov [ebx], ax\nmov [ebx+2], cs\n"
               "mov eax, edx\nadd eax, nxt - l0\njmp eax\n"
               "nxt:\ndb 0x66, 0x9A\neai:\ndw 0\ndw 0\njmp d\nfn:\nmov ax, 0x1234\ndb 0x66, 0xCB\nd:"),
    Form("jmpf_dir_es", "ctl", "26 EA ptr16:16 (접두사, ilen 6)", mn="jmp",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, eai - l0\nmov dx, ax\n"
             "add ax, t - l0\nmov [bx], ax\nmov [bx+2], cs\n"
             "mov ax, dx\nadd ax, nxt - l0\njmp ax\n"
             "nxt:\ndb 0x26, 0xEA\neai:\ndw 0\ndw 0\nmov ax, 0xdead\nt:\nmov ax, 0x1234",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, eai - l0\nmov edx, eax\n"
               "add eax, t - l0\nmov [ebx], eax\nmov [ebx+4], cs\n"
               "mov eax, edx\nadd eax, nxt - l0\njmp eax\n"
               "nxt:\ndb 0x26, 0xEA\neai:\ndd 0\ndw 0\nmov ax, 0xdead\nt:\nmov ax, 0x1234"),
    Form("jmpf_ind32", "ctl", "66 FF /5 m16:32", mn="jmp",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, s - l0\nadd ax, t - l0\nmov [bx], ax\n"
             "mov word [bx+2], 0\nmov [bx+4], cs\ndb 0x66\njmp far [bx]\nmov ax, 0xdead\nt:\nmov ax, 0x1234\njmp d\ns:\ndd 0\ndw 0\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, s - l0\nadd eax, t - l0\nmov [ebx], ax\n"
               "mov [ebx+2], cs\ndb 0x66\njmp far [ebx]\nmov ax, 0xdead\nt:\nmov ax, 0x1234\njmp d\ns:\ndd 0\nd:"),
    Form("callf_ind32", "ctl", "66 FF /3 m16:32 + 66 CB", mn="call",
         asm="call l0\nl0:\npop ax\nmov bx, ax\nadd bx, s - l0\nadd ax, fn - l0\nmov [bx], ax\n"
             "mov word [bx+2], 0\nmov [bx+4], cs\ndb 0x66\ncall far [bx]\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\ndb 0x66, 0xCB\ns:\ndd 0\ndw 0\nd:",
         asm32="call l0\nl0:\npop eax\nmov ebx, eax\nadd ebx, s - l0\nadd eax, fn - l0\nmov [ebx], ax\n"
               "mov [ebx+2], cs\ndb 0x66\ncall far [ebx]\njmp d\nmov ax, 0xdead\nfn:\nmov ax, 0x1234\ndb 0x66, 0xCB\ns:\ndd 0\nd:"),

    # ===== CLS_STK (tcpustk.com): stack operations (run on a scratch stack) =====
    Form("push_r16", "stk", "50+r",  asm="push ax",        expect=[0x50], undef=0),
    Form("push_r32", "stk", "66 50+r", asm="push eax",     expect=[0x66, 0x50], undef=0),
    Form("pop_r16",  "stk", "58+r",  asm="pop bx",         expect=[0x5B], undef=0),
    Form("pop_r32",  "stk", "66 58+r", asm="pop ebx",      expect=[0x66, 0x5B], undef=0),
    Form("pusha",    "stk", "60",    asm="pusha",          expect=[0x60], undef=0),
    Form("popa",     "stk", "61",    asm="popa",           expect=[0x61], undef=0),
    Form("pushad",   "stk", "66 60", asm="pushad",         expect=[0x66, 0x60], undef=0),
    Form("popad",    "stk", "66 61", asm="popad",          expect=[0x66, 0x61], undef=0),
    Form("push_i16", "stk", "68 iw", asm="push word 0x1234", expect=[0x68, 0x34, 0x12], undef=0, rnd=2),
    Form("push_i8",  "stk", "6A ib", asm="push byte 5",    expect=[0x6A, 0x05], undef=0, rnd=1),
    # --- blind-spot round (2026-06-06): SP forms, mem operands, Sregs --------
    # PUSH SP pushes the PRE-decrement value (286+); POP SP loads the popped
    # value as the final SP (the engine tag-seeds a safe in-window value at the
    # stack top so the epilogue's flag capture can't smash anything).  The mem
    # forms ride a tag-seeded EBX window pointer.  POP FS exercises the
    # real-mode Sreg load (descriptor-cache preservation — the ctl-round fix's
    # path) with a random selector; the fold reads FS back via mov ax,fs.
    Form("push_sp",  "stk", "54",        asm="push sp",       expect=[0x54], undef=0),
    Form("pop_sp",   "stk", "5C",        asm="pop sp",        expect=[0x5C], undef=0),
    Form("push_m16", "stk", "FF /6 [bx]", asm="push word [bx]", expect=[0xFF, 0x37], undef=0),
    Form("pop_m16",  "stk", "8F /0 [bx]", asm="pop word [bx]",  expect=[0x8F, 0x07], undef=0),
    Form("push_ds",  "stk", "1E",        asm="push ds",       expect=[0x1E], undef=0),
    Form("push_cs",  "stk", "0E",        asm="push cs",       expect=[0x0E], undef=0),
    Form("push_fs",  "stk", "0F A0",     asm="push fs",       expect=[0x0F, 0xA0], undef=0),
    Form("pop_fs",   "stk", "0F A1",     asm="pop fs",        expect=[0x0F, 0xA1], undef=0),
    # 32-bit operand-size segment push/pop (o32 prefix).  The stack slot a
    # segment push/pop consumes is the OPERAND size (4 here), NOT the 16-bit
    # selector width — POP Sreg under a 32-bit operand size advances SP by 4
    # (low 16 = selector, upper 16 discarded).  ih_pop_seg used the segment
    # register width (2) for the SP delta, so a 32-bit POP Sreg left SP 2 short
    # — invisible in every 16-bit form here, fatal in 32-bit PM (the Doom /
    # DOS4GW `push ds; pop es` freeze).  fold_out checks SP-advance + FS, so a
    # regressed POP width shows as a sweep SP mismatch.
    Form("push_fs32", "stk", "66 0F A0", asm="o32 push fs",   expect=[0x66, 0x0F, 0xA0], undef=0),
    Form("pop_fs32",  "stk", "66 0F A1", asm="o32 pop fs",    expect=[0x66, 0x0F, 0xA1], undef=0),
    Form("push_ds32", "stk", "66 1E",    asm="o32 push ds",   expect=[0x66, 0x1E], undef=0),
    # ENTER with nesting level > 0: level-1 display copies read down from BP
    # (tag-seeded to the window top) + the frame-pointer push — the one branch
    # of ih_enter the level-0 form never touches.  sub bp,sp normalizes the
    # folded BP like the level-0 form.
    Form("enter_lvl3", "stk", "C8 iw 03", raw=[0xC8, 0x08, 0x00, 0x03, 0x29, 0xE5], undef=0),
    Form("enter_lvl8", "stk", "C8 iw 08", raw=[0xC8, 0x08, 0x00, 0x08, 0x29, 0xE5], undef=0),
    # flags push/pop (IF/TF are masked out of the inputs so the scratch window
    # stays interrupt-safe; POPF/POPFD load the arithmetic flags from the stack)
    Form("pushf",  "stk", "9C",    asm="pushf",  expect=[0x9C], undef=0),
    Form("popf",   "stk", "9D",    asm="popf",   expect=[0x9D], undef=0),
    Form("pushfd", "stk", "66 9C", asm="pushfd", expect=[0x66, 0x9C], undef=0),
    Form("popfd",  "stk", "66 9D", asm="popfd",  expect=[0x66, 0x9D], undef=0),
    # ENTER/LEAVE: stack-frame setup/teardown.  Snippets keep the result
    # layout-independent — ENTER normalizes BP to the frame size (sub bp,sp);
    # LEAVE undoes a frame built by ENTER, so BP returns to the input value.
    Form("enter", "stk", "C8 iw ib", mn="enter", asm="enter 8,0\nsub bp,sp"),
    Form("leave", "stk", "C9",       mn="leave", asm="enter 4,0\nleave"),
    # MIXED operand/stack size: 32-bit-operand ENTER/LEAVE on the 16-bit real-mode
    # stack (SS.B=0).  ih_enter/ih_leave keep operand width (wo=4: push/frame/EBP)
    # INDEPENDENT of stack width (spmask=0xFFFF: SP wrap) — the 6fb3487 fix.  This
    # is the wo≠stack direction the level-0/16-bit forms never exercise (the Doom
    # case is the opposite mix, 16-op/32-stack, which needs a 32-bit-SS harness).
    # o32 enter 8,0 ; o32 sub ebp,esp  /  o32 enter 4,0 ; o32 leave  (raw snippets).
    Form("enter32", "stk", "66 C8 iw ib", mn="enter",
         raw=[0x66, 0xC8, 0x08, 0x00, 0x00, 0x66, 0x29, 0xE5]),
    Form("leave32", "stk", "66 C9",       mn="leave",
         raw=[0x66, 0xC8, 0x04, 0x00, 0x00, 0x66, 0xC9]),
]

# ===== CLS_STK32 (tcpus32.com): 16-op ENTER/LEAVE on a 32-bit stack (SS.B=1) =====
# The OTHER mixed direction (16-op / 32-stack) — the actual Doom DOS4GW case the
# 6fb3487 fix targeted (ih_enter ssz32=1, wo=2: ESP-wide running pointer but 16-bit
# push/BP).  The stk class can't reach SS.B=1 in real mode, so tcpus32.c runs these
# (byte-identical to the 16-bit stk enter/leave) inside PM16 with SS = a B=1 data32
# descriptor.  Same scratch-stack capture as the stk engine (32-bit GPR frame + SP
# advance + window).  sub bp,sp normalizes the folded BP to the frame size.
# Axis-8 (B-bit) increment ① — the CORE stack-pointer-width forms on SS.B=1.
# The stk catalog above runs ENTIRELY on the real-mode 16-bit stack (SS.B=0, SP);
# only ENTER/LEAVE were previously exercised on a 32-bit stack.  These forms
# re-run the pure GPR/immediate/PUSHA-POPA push/pop path on the flat B=1 data32
# SS (tcpus32.c sel 0x18, ESP carries the LINEAR scratch top so its upper bits
# are live) — the ih_push / ih_pop / ih_pusha / ih_popa `ssz32=1` branch
# (spmask=0xFFFFFFFF, full-ESP running pointer + writeback) the SS.B=0 stk class
# can never reach.  Byte-identical to the stk forms (the B-bit comes from the SS
# descriptor, not the opcode).  No flags/seg-load/mem-operand, so tcpus32's
# generic register+window seeding drives them with no per-form fix-up.
_STK32 = [
    ("s32_enter",      [0xC8, 0x08, 0x00, 0x00, 0x29, 0xE5], "enter"),  # enter 8,0 ; sub bp,sp
    ("s32_leave",      [0xC8, 0x04, 0x00, 0x00, 0xC9],       "leave"),  # enter 4,0 ; leave
    ("s32_enter_lvl3", [0xC8, 0x08, 0x00, 0x03, 0x29, 0xE5], "enter"),  # enter 8,3 ; sub bp,sp — nested display (level>0)
    # s32_enter_lvl3 (enter 8,3): the nested-display path (level>0) on a 32-bit
    # stack.  ih_enter uses full EBP for the [EBP-2i] display base — matching Bochs
    # ENTER16 (stack.cc).  Verified jit==HV under BOTH oracles in a clean build
    # (checksum incl. specials, and markverify 5000-case-per-form full-state diff =
    # mismatch 0).  A transient divergence seen during development was tied to
    # uncommitted instrumentation shifting g_scr_lin to a knife-edge layout; it does
    # not reproduce in any clean build.  See project_stk32_harness_enter_lvl_bug.
    ("s32_push_r16",   [0x50],       "push"),   # push ax  — ih_push  w=2, ssz32=1
    ("s32_push_r32",   [0x66, 0x50], "push"),   # push eax — ih_push  w=4, ssz32=1
    ("s32_pop_r16",    [0x5B],       "pop"),    # pop  bx  — ih_pop   w=2, ssz32=1
    ("s32_pop_r32",    [0x66, 0x5B], "pop"),    # pop  ebx — ih_pop   w=4, ssz32=1
    ("s32_pusha",      [0x60],       "pusha"),  # 8×word push, ESP-wide running pointer
    ("s32_popa",       [0x61],       "popa"),   # 8×word pop  (SP slot discarded)
    ("s32_pushad",     [0x66, 0x60], "pushad"), # 8×dword push
    ("s32_popad",      [0x66, 0x61], "popad"),  # 8×dword pop
    ("s32_push_i16",   [0x68, 0x34, 0x12], "push"),  # push imm16
    ("s32_push_i8",    [0x6A, 0x05],       "push"),  # push imm8 (sign-extended)
    # axis-8 ② — the two ssz32 helpers ① never reached, on SS.B=1:
    #   do_pushf / do_popf (own ESP-wide sp handling, separate from ih_push), and
    #   ih_pop_seg (opw-wide SP consumption — the Doom `push ds;pop es` bug × B-bit).
    # popf/popfd read a masked flags word seeded at the 32-bit stack top; pop_fs*
    # read a valid selector (0x10) — see tcpus32.c fix_form_seed().
    ("s32_pushf",      [0x9C],       "pushf"),   # do_pushf w=2, ssz32=1
    ("s32_popf",       [0x9D],       "popf"),    # do_popf  w=2, ssz32=1
    ("s32_pushfd",     [0x66, 0x9C], "pushfd"),  # do_pushf w=4, ssz32=1
    ("s32_popfd",      [0x66, 0x9D], "popfd"),   # do_popf  w=4, ssz32=1
    ("s32_pop_fs",     [0x0F, 0xA1],       "pop"),  # POP FS 16-op → ih_pop_seg SP+=2
    ("s32_pop_fs32",   [0x66, 0x0F, 0xA1], "pop"),  # POP FS 32-op → ih_pop_seg SP+=4
    # ★RET imm16 on SS.B=1: 팝(2·4) 뒤 ESP += imm16 (ESP 폭 = SS.D).
    #   ctl 의 `ret_imm`/`ret_imm32` 와 같은 폼을 손으로 적은 것 (rel 은 계산값).
    #   push ax ×2 ; call fn ; jmp d ; fn: mov ax,0x1234 ; ret 4 ; d:
    ("s32_ret_imm",    [0x50, 0x50, 0xE8, 0x02, 0x00, 0xEB, 0x06,
                        0xB8, 0x34, 0x12, 0xC2, 0x04, 0x00], "ret"),
    #   push eax ×2 ; o32 call fn ; jmp d ; fn: mov ax,0x1234 ; o32 ret 8 ; d:
    ("s32_ret_imm32",  [0x66, 0x50, 0x66, 0x50, 0x66, 0xE8, 0x02, 0x00, 0x00, 0x00, 0xEB, 0x07,
                        0xB8, 0x34, 0x12, 0x66, 0xC2, 0x08, 0x00], "ret"),
    # ★RETF imm16 의 «접두사 낀 폼».  마커 0x1234 위에
    #   0x5555 를 얹고 프레임을 쌓아 `retf 2` 로 돌아온 뒤 `pop ax`: 즉치가 적용됐으면
    #   0x1234, 버려졌으면 0x5555.  `o32 retf 2`(66 CA, ilen 4)가 Win95 KERNEL32 의
    #   `retf 14h` 를 죽인 그 폼이다 — 즉치 유무를 `ilen==3` 으로 유도하면 버려진다.
    #   push 0x1234 ; push 0x5555 ; call l0 ; l0: pop ax ; add ax,t-l0 ; push cs ; push ax ;
    #   retf 2 ; mov ax,0xdead ; t: pop ax
    ("s32_retf_imm",   [0x68, 0x34, 0x12, 0x68, 0x55, 0x55, 0xE8, 0x00, 0x00, 0x58, 0x83, 0xC0,
                        0x0C, 0x0E, 0x50, 0xCA, 0x02, 0x00, 0xB8, 0xAD, 0xDE, 0x58], "retf"),
    #   … ; push 0 ; push cs ; push 0 ; push ax ; o32 retf 2 ; mov ax,0xdead ; t: pop ax
    ("s32_retfd_imm",  [0x68, 0x34, 0x12, 0x68, 0x55, 0x55, 0xE8, 0x00, 0x00, 0x58, 0x83, 0xC0,
                        0x11, 0x6A, 0x00, 0x0E, 0x6A, 0x00, 0x50, 0x66, 0xCA, 0x02, 0x00, 0xB8,
                        0xAD, 0xDE, 0x58], "retf"),
]
for _tag, _raw, _mn in _STK32:
    CATALOG.append(Form(_tag, "stk32", "stk catalog on SS.B=1", raw=_raw, mn=_mn))

# --- Stage 2 batch 4 (register, runs on the int engine): CMOVcc, double-shift,
#     exchange-add.  686/386 additions. ---
_CMOV = [("cmovo", 0x40), ("cmovno", 0x41), ("cmovb", 0x42), ("cmovnb", 0x43),
         ("cmovz", 0x44), ("cmovnz", 0x45), ("cmovbe", 0x46), ("cmovnbe", 0x47),
         ("cmovs", 0x48), ("cmovns", 0x49), ("cmovp", 0x4A), ("cmovnp", 0x4B),
         ("cmovl", 0x4C), ("cmovnl", 0x4D), ("cmovle", 0x4E), ("cmovnle", 0x4F)]
for _nm, _op in _CMOV:
    CATALOG.append(Form(_nm, "int", "0F %02X /r" % _op, asm="%s ax,bx" % _nm,
                        expect=[0x0F, _op, 0xC3], undef=0))   # CMOV changes no flags
CATALOG += [
    # SHLD/SHRD: double-precision shift; AF undef, OF undef for count != 1.
    # 16-bit SHLD/SHRD by CL: a real CPU and the JIT (and Bochs) legitimately
    # DIFFER for count > 16 — Intel SDM leaves the result UNDEFINED there (count > the
    # 16-bit operand size).  So mask CL into the defined range (0..15) with a snippet
    # before the shift; testing the undefined region would only compare two valid-but-
    # different host/jit behaviours.  The 5-bit count mask itself is still covered by
    # the 32-bit by-CL forms (count 0..31, all defined for a 32-bit operand).
    Form("shld_cl",   "int", "0F A5 /r (CL&=0x0F: defined counts only)", mn="shld",
         asm="and cl,0x0f\nshld ax,bx,cl",  undef=SHF_UNDEF),
    Form("shld_imm",  "int", "0F A4 /r ib", asm="shld ax,bx,5",    expect=[0x0F, 0xA4, 0xD8, 0x05], undef=SHF_UNDEF),
    Form("shrd_cl",   "int", "0F AD /r (CL&=0x0F: defined counts only)", mn="shrd",
         asm="and cl,0x0f\nshrd ax,bx,cl",  undef=SHF_UNDEF),
    Form("shrd_imm",  "int", "0F AC /r ib", asm="shrd ax,bx,5",    expect=[0x0F, 0xAC, 0xD8, 0x05], undef=SHF_UNDEF),
    Form("shld_cl32", "int", "66 0F A5 /r", asm="shld eax,ebx,cl", expect=[0x66, 0x0F, 0xA5, 0xD8], osz=32, undef=SHF_UNDEF),
    Form("shrd_cl32", "int", "66 0F AD /r", asm="shrd eax,ebx,cl", expect=[0x66, 0x0F, 0xAD, 0xD8], osz=32, undef=SHF_UNDEF),
    # XADD: exchange-and-add (full flags)
    Form("xadd",   "int", "0F C1 /r",    asm="xadd bx,cx",   expect=[0x0F, 0xC1, 0xCB], undef=0),
    Form("xadd32", "int", "66 0F C1 /r", asm="xadd ebx,ecx", expect=[0x66, 0x0F, 0xC1, 0xCB], osz=32, undef=0),
    # BSF/BSR: bit scan.  When the source is 0 the destination is UNDEFINED, so
    # the snippet normalizes it (jnz past a "mov dest,-1") to stay deterministic;
    # only ZF is a defined flag.
    Form("bsf",   "int", "0F BC /r",    mn="bsf", undef=BSF_UNDEF,
         asm="bsf ax,bx\njnz d\nmov ax,0xffff\nd:"),
    Form("bsr",   "int", "0F BD /r",    mn="bsr", undef=BSF_UNDEF,
         asm="bsr ax,bx\njnz d\nmov ax,0xffff\nd:"),
    Form("bsf32", "int", "66 0F BC /r", mn="bsf", osz=32, undef=BSF_UNDEF,
         asm="bsf eax,ebx\njnz d\nmov eax,0xffffffff\nd:"),
    Form("bsr32", "int", "66 0F BD /r", mn="bsr", osz=32, undef=BSF_UNDEF,
         asm="bsr eax,ebx\njnz d\nmov eax,0xffffffff\nd:"),
    # LEA: address computation into a register (no memory access, no flags) — the
    # base/index registers hold g_in data, so the result is layout-independent.
    # Exercises 16-bit addressing and 32-bit SIB with scale 1/2/4/8.
    Form("lea_bxsi",   "int", "8D /r [bx+si]",      asm="lea ax,[bx+si]",        expect=[0x8D, 0x00], undef=0),
    Form("lea_bxsid8", "int", "8D /r [bx+si+d8]",   asm="lea ax,[bx+si+4]",      expect=[0x8D, 0x40, 0x04], undef=0, rnd=1),
    Form("lea_bxd16",  "int", "8D /r [bx+d16]",     asm="lea ax,[bx+0x100]",     expect=[0x8D, 0x87, 0x00, 0x01], undef=0, rnd=2),
    Form("lea_bpdi",   "int", "8D /r [bp+di+d8]",   asm="lea cx,[bp+di+8]",      expect=[0x8D, 0x4B, 0x08], undef=0, rnd=1),
    Form("lea_sib4",   "int", "66 67 8D /r [ebx+ecx*4]",   mn="lea", osz=32,
         asm="lea eax,[ebx+ecx*4]",      expect=[0x66, 0x67, 0x8D, 0x04, 0x8B], undef=0),
    Form("lea_sib8d",  "int", "66 67 8D /r [ebx+ecx*8+d8]", mn="lea", osz=32,
         asm="lea eax,[ebx+ecx*8+0x10]", expect=[0x66, 0x67, 0x8D, 0x44, 0xCB, 0x10], undef=0, rnd=1),
    Form("lea_sib2d",  "int", "66 67 8D /r [ecx*2+d8]",     mn="lea", osz=32,
         asm="lea eax,[ecx*2+0x20]",     expect=[0x66, 0x67, 0x8D, 0x44, 0x09, 0x20], undef=0, rnd=1),
    # CPUID: static CPU info (deterministic for the emulated CPU); no flags
    Form("cpuid", "int", "0F A2", asm="cpuid", expect=[0x0F, 0xA2], undef=0),
    # SMSW (CR0 low 16, deterministic), SALC (AL = CF ? FF : 00, undocumented),
    # CMPXCHG (compare AX with r/m; swap on equal; full flags)
    Form("smsw",      "int", "0F 01 /4", asm="smsw ax",        expect=[0x0F, 0x01, 0xE0], undef=0),
    Form("salc",      "int", "D6",       asm="salc",           expect=[0xD6], undef=0),
    Form("cmpxchg",   "int", "0F B1 /r", asm="cmpxchg bx,cx",  expect=[0x0F, 0xB1, 0xCB], undef=0),
    Form("cmpxchg32", "int", "66 0F B1 /r", asm="cmpxchg ebx,ecx", expect=[0x66, 0x0F, 0xB1, 0xCB], osz=32, undef=0),
    # cache writeback/invalidate — CPL0 (real mode), guest-visible no-op (the
    # JIT models no cache; native HV likewise leaves guest state intact).
    # Verifies ih_wbinvd advances RIP and corrupts nothing.  APPENDED at the int
    # tail so the shared global PRNG stream (and every prior form's golden) is
    # unchanged — only these two cksum lines are added to the golden.
    Form("wbinvd", "int", "0F 09", asm="wbinvd", expect=[0x0F, 0x09], undef=0),
    Form("invd",   "int", "0F 08", asm="invd",   expect=[0x0F, 0x08], undef=0),
]

# ===== CLS_FPU (tcpufpu.com): x87 floating point =====
# The engine seeds ST0..ST7 and captures FNSAVE; the op operates on the stack.
CATALOG += [
    Form("fadd",    "fpu", "D8 C1", asm="fadd st0,st1",   expect=[0xD8, 0xC1], undef=0),
    Form("faddp",   "fpu", "DE C1", asm="faddp st1,st0",  expect=[0xDE, 0xC1], undef=0),
    Form("fmul",    "fpu", "D8 C9", asm="fmul st0,st1",   expect=[0xD8, 0xC9], undef=0),
    Form("fmulp",   "fpu", "DE C9", asm="fmulp st1,st0",  expect=[0xDE, 0xC9], undef=0),
    Form("fsub",    "fpu", "D8 E1", asm="fsub st0,st1",   expect=[0xD8, 0xE1], undef=0),
    Form("fsubp",   "fpu", "DE E9", asm="fsubp st1,st0",  expect=[0xDE, 0xE9], undef=0),
    Form("fsubr",   "fpu", "D8 E9", asm="fsubr st0,st1",  expect=[0xD8, 0xE9], undef=0),
    Form("fdiv",    "fpu", "D8 F1", asm="fdiv st0,st1",   expect=[0xD8, 0xF1], undef=0),
    Form("fdivp",   "fpu", "DE F9", asm="fdivp st1,st0",  expect=[0xDE, 0xF9], undef=0),
    Form("fdivr",   "fpu", "D8 F9", asm="fdivr st0,st1",  expect=[0xD8, 0xF9], undef=0),
    Form("fabs",    "fpu", "D9 E1", asm="fabs",           expect=[0xD9, 0xE1], undef=0),
    Form("fchs",    "fpu", "D9 E0", asm="fchs",           expect=[0xD9, 0xE0], undef=0),
    # ★§x87-reg-ud (2026-09-18) — 예약 reg-form 인코딩은 #UD 다 (Bochs BX_IA_ERROR = 실리콘 실측).  폴트 벡터가
    #   체크섬에 접히므로(g_fault_vec) JIT 이 «합성» 한 #UD 와 VM(실리콘) 의 #UD 가 같아야 한다.  각 op 의 예약
    #   구간에서 하나씩 — PLAIN 범위에 숨었던 것(D9 E2 · DE D8 — 전엔 호스트 SIGILL 로 VMM 이 죽었다)과
    #   NONE 범위(DA E0 · DB E5 · DD F0 · DF E1 — 전엔 갭).  FPLEGACY 셋(DB E0/E1/E4)은 무동작으로 실행된다.
    Form("fud_d9e2", "fpu", "D9 E2", raw=[0xD9, 0xE2], undef=0),
    Form("fud_ded8", "fpu", "DE D8", raw=[0xDE, 0xD8], undef=0),
    Form("fud_dae0", "fpu", "DA E0", raw=[0xDA, 0xE0], undef=0),
    Form("fud_dbe5", "fpu", "DB E5", raw=[0xDB, 0xE5], undef=0),
    Form("fud_ddf0", "fpu", "DD F0", raw=[0xDD, 0xF0], undef=0),
    Form("fud_dfe1", "fpu", "DF E1", raw=[0xDF, 0xE1], undef=0),
    Form("fsetpm",   "fpu", "DB E4", raw=[0xDB, 0xE4], undef=0),
    Form("feni",     "fpu", "DB E0", raw=[0xDB, 0xE0], undef=0),
    Form("fucompp",  "fpu", "DA E9", asm="fucompp",        expect=[0xDA, 0xE9], undef=0),
    Form("fsqrt",   "fpu", "D9 FA", asm="fsqrt",          expect=[0xD9, 0xFA], undef=0),
    Form("frndint", "fpu", "D9 FC", asm="frndint",        expect=[0xD9, 0xFC], undef=0),
    Form("fxch",    "fpu", "D9 C9", asm="fxch st1",       expect=[0xD9, 0xC9], undef=0),
    Form("fcom",    "fpu", "D8 D1", asm="fcom st1",       expect=[0xD8, 0xD1], undef=0),
    Form("fcomp",   "fpu", "D8 D9", asm="fcomp st1",      expect=[0xD8, 0xD9], undef=0),
    Form("fscale",  "fpu", "D9 FD", asm="fscale",         expect=[0xD9, 0xFD], undef=0),
    # push-constants (need a free stack slot — prologue leaves two)
    Form("fld1",    "fpu", "D9 E8", asm="fld1",           expect=[0xD9, 0xE8], undef=0),
    Form("fldz",    "fpu", "D9 EE", asm="fldz",           expect=[0xD9, 0xEE], undef=0),
    Form("fldpi",   "fpu", "D9 EB", asm="fldpi",          expect=[0xD9, 0xEB], undef=0),
    Form("fldl2e",  "fpu", "D9 EA", asm="fldl2e",         expect=[0xD9, 0xEA], undef=0),
    Form("fldl2t",  "fpu", "D9 E9", asm="fldl2t",         expect=[0xD9, 0xE9], undef=0),
    Form("fldlg2",  "fpu", "D9 EC", asm="fldlg2",         expect=[0xD9, 0xEC], undef=0),
    Form("fldln2",  "fpu", "D9 ED", asm="fldln2",         expect=[0xD9, 0xED], undef=0),
    # transcendental / examine (operate on ST0; deterministic on the real FPU)
    Form("fsin",    "fpu", "D9 FE", asm="fsin",           expect=[0xD9, 0xFE], undef=0),
    Form("fcos",    "fpu", "D9 FF", asm="fcos",           expect=[0xD9, 0xFF], undef=0),
    Form("fptan",   "fpu", "D9 F2", asm="fptan",          expect=[0xD9, 0xF2], undef=0),
    Form("fpatan",  "fpu", "D9 F3", asm="fpatan",         expect=[0xD9, 0xF3], undef=0),
    Form("f2xm1",   "fpu", "D9 F0", asm="f2xm1",          expect=[0xD9, 0xF0], undef=0),
    Form("fyl2x",   "fpu", "D9 F1", asm="fyl2x",          expect=[0xD9, 0xF1], undef=0),
    Form("fyl2xp1", "fpu", "D9 F9", asm="fyl2xp1",        expect=[0xD9, 0xF9], undef=0),
    Form("fsincos", "fpu", "D9 FB", asm="fsincos",        expect=[0xD9, 0xFB], undef=0),
    Form("fxtract", "fpu", "D9 F4", asm="fxtract",        expect=[0xD9, 0xF4], undef=0),
    Form("fprem",   "fpu", "D9 F8", asm="fprem",          expect=[0xD9, 0xF8], undef=0),
    Form("fprem1",  "fpu", "D9 F5", asm="fprem1",         expect=[0xD9, 0xF5], undef=0),
    Form("ftst",    "fpu", "D9 E4", asm="ftst",           expect=[0xD9, 0xE4], undef=0),
    Form("fxam",    "fpu", "D9 E5", asm="fxam",           expect=[0xD9, 0xE5], undef=0),
    # ---- multi-op NATIVE FP RUN (§block-ab 의 x87 차원) ----
    #
    # ★나머지 x87 폼은 하나같이 «FP op 하나» 이고, 그 op 은 엔진 프롤로그의
    #   `fld qword [imm16]` 여덟과 **같은 네이티브 FP 블록**에 들어간다.  그 블록은
    #   `memcount > 0` 이라 `b->pure` 가 0 이고, §block-ab 는 순수 블록만 되감으므로
    #   **x87 잔류를 안 본다**.  즉 여러-op FP 블록의 상태 인계는 아래 폼들이 없으면
    #   어느 오라클도 판정하지 않는다.
    #
    # ★★선두의 **`JMP $+2`** 가 그 블록을 끊는다.
    #   FP 와 정수 명령은 한 블록 안에 섞이므로(`fpu_live` 인 채로 비-FP op 이 와도
    #   번역이 블록을 안 끝낸다) `NOP` 으로는 안 끊기고, 이 폼들이 프롤로그와 한
    #   블록이 되어 `memcount > 0` → **§block-ab 가 못 본다**.
    #   ∴ 끊는 일을 **분기 종결자**에게 맡긴다 — `EB 00` 은 다음
    #   바이트로 떨어지므로 의미는 NOP 과 같고, 블록만 끊는다.  뒤따르는 FP op 이
    #   `k == 0` 으로 새 블록을 열어 **메모리 접근 0 인 블록**이 선다 (`b->pure`=1).
    # ★★`NOP` 은 **FP op 들 «사이»** 에 둔다 — 상주 구간 안의 비-FP 명령이라는,
    #   FP·정수 혼합 블록의 바로 그 모양이다.  **순수 혼합 블록**이 서서
    #   §block-ab 가 되감아 대조한다.  즉 이 폼은 혼합 블록의 잔류 인계를 무는 표본이다.
    # ★★**꼬리에도 `JMP $+2` 가 있다 — 그게 없으면 채널이 통째로 안 문다.**
    #   에필로그의 `FNSAVE [imm16]` 은 x87 mem-form 표에 없어(`x87_mem_len`=0)
    #   핸들러-CALL 로 가고, 그 CALL 이 `jit_side_effect` 로 **`has_mem` 을 세운다**
    #   → 블록이 비순수가 되어 §block-ab 가 안 되감는다.  번역은 FNSAVE 앞에서
    #   블록을 끊어 주지 않으므로 **끊는 일을 폼이 명시적으로** 해야 한다.  꼬리
    #   `EB 00` 이 없으면 「x87 이 움직인 블록」이 0 이 된다.
    #
    # 스택 예산: 프롤로그가 ST0=val2 · ST1=val3 에 빈 칸 둘을 남긴다.  아래 셋 중
    # 어느 것도 순증 push 가 없다(전부 제자리 연산).
    Form("fprun2",  "fpu", "EB00 D8C1 90 D8C9 EB00",
         raw=[0xEB, 0x00, 0xD8, 0xC1, 0x90, 0xD8, 0xC9, 0xEB, 0x00], undef=0),
                                            # jmp $+2; fadd st0,st1; nop; fmul st0,st1; jmp $+2
    Form("fprun4",  "fpu", "EB00 D9E0 D9E1 90 D9FA D9C9 EB00",
         raw=[0xEB, 0x00, 0xD9, 0xE0, 0xD9, 0xE1, 0x90, 0xD9, 0xFA, 0xD9, 0xC9,
              0xEB, 0x00], undef=0),        # jmp $+2; fchs; fabs; nop; fsqrt; fxch st1; jmp $+2
    # ★FCOMI 는 호스트 산술 플래그를 «쓰고»(X87RC_FCOMI) FCMOVcc 는 그것을 «읽는다»
    #   (X87RC_FCMOV).  한 FP 블록 안에서 `flags_live` 와 `fpu_live` 가 **교차하는**
    #   유일한 자리라, 잔류 계약이 가장 먼저 깨질 모양이다.
    #   ★사이의 `NOP` 이 그 교차를 **한 칸 벌린다** — 잔류 플래그가 비-FP 명령을
    #     넘어 FCMOVcc 까지 살아야 한다.
    Form("fpruncc", "fpu", "EB00 DBF1 90 DAC1 EB00",
         raw=[0xEB, 0x00, 0xDB, 0xF1, 0x90, 0xDA, 0xC1, 0xEB, 0x00], undef=0),
                                     # jmp $+2; fcomi st0,st1; nop; fcmovb st0,st1; jmp $+2
    # ★★상주 구간 «안» 에서 **바일**이 나는 표본 — §x87-deferred-flush 를 태운다.
    #   `OUT 0x80, AL`(미할당 포트 = 무해)은 §irq-window 를 달고 나오고, 그 창은
    #   초인종(`g_jit_exit` · `__pic_irq_dirty`)이 서 있으면 **그 명령까지 커밋하고
    #   에필로그로 빠진다**.  그때 게스트 FP 는 아직 호스트 FPU 에 얹혀 있고, 그 바일
    #   바이트에는 flush 가 «없다» — 내려 주는 것은 JIT 을 나가는 C 자리
    #   (`jit_fpu_settle`)뿐이다.  ∴ 그것이 빠지면 뒤따르는 `FMUL` 이 낡은 이미지
    #   위에서 돌아 **체크섬이 갈린다**.
    # ★경로는 비결정적이고(초인종이 언제 서는지는 PIT 나름) **결과는 결정적**이다 —
    #   오라클에 딱 맞는 모양이다.  AL 은 안 바뀌고(OUT 은 읽기가 없다) FNSAVE 이미지에
    #   도 안 들어간다.
    Form("fpruniow", "fpu", "EB00 D8C1 E680 D8C9 EB00",
         raw=[0xEB, 0x00, 0xD8, 0xC1, 0xE6, 0x80, 0xD8, 0xC9, 0xEB, 0x00], undef=0),
                                     # jmp $+2; fadd st0,st1; out 0x80,al; fmul st0,st1; jmp $+2
]

# ===== CLS_MMX (tcpummx.com): MMX (reg-reg, 0F xx C1) =====
_MMX = [
    ("paddb", 0xFC), ("paddw", 0xFD), ("paddd", 0xFE),
    ("paddsb", 0xEC), ("paddsw", 0xED), ("paddusb", 0xDC), ("paddusw", 0xDD),
    ("psubb", 0xF8), ("psubw", 0xF9), ("psubd", 0xFA),
    ("psubsb", 0xE8), ("psubsw", 0xE9), ("psubusb", 0xD8), ("psubusw", 0xD9),
    ("pand", 0xDB), ("pandn", 0xDF), ("por", 0xEB), ("pxor", 0xEF),
    ("pcmpeqb", 0x74), ("pcmpeqw", 0x75), ("pcmpeqd", 0x76),
    ("pcmpgtb", 0x64), ("pcmpgtw", 0x65), ("pcmpgtd", 0x66),
    ("psllw", 0xF1), ("pslld", 0xF2), ("psllq", 0xF3),
    ("psrlw", 0xD1), ("psrld", 0xD2), ("psrlq", 0xD3), ("psraw", 0xE1), ("psrad", 0xE2),
    ("pmullw", 0xD5), ("pmulhw", 0xE5), ("pmaddwd", 0xF5),
    ("punpcklbw", 0x60), ("punpcklwd", 0x61), ("punpckldq", 0x62),
    ("punpckhbw", 0x68), ("punpckhwd", 0x69), ("punpckhdq", 0x6A),
    ("packsswb", 0x63), ("packuswb", 0x67), ("packssdw", 0x6B),
]
for _nm, _op in _MMX:
    CATALOG.append(Form(_nm, "mmx", "0F %02X /r" % _op, asm="%s mm0,mm1" % _nm,
                        expect=[0x0F, _op, 0xC1], undef=0))
# ★mem 폼·imm8 폼.  [disp16] 은 RND_ABS16 이 엔진의
#   시드 배열(g_mmval) 주소로 채운다 — 읽기는 무작위 시드, 저장은 그 위에 (결정적).
#   ★BITS 32 표에선 [0x1234] 가 disp32 로 조립되는데 rnd=2 가 하위 두 바이트를 채우고 상위는 0 —
#     mem 클래스의 abs 폼이 같은 규약으로 돈다.
CATALOG.append(Form("paddb_m",  "mmx", "0F FC /r [d16]", asm="paddb mm0,[0x1234]",  undef=0, rnd=2, rnd_kind="RND_ABS16"))
CATALOG.append(Form("movq_ld_m","mmx", "0F 6F /r [d16]", asm="movq mm0,[0x1234]",   undef=0, rnd=2, rnd_kind="RND_ABS16"))
CATALOG.append(Form("movq_st_m","mmx", "0F 7F /r [d16]", asm="movq [0x1234],mm0",   undef=0, rnd=2, rnd_kind="RND_ABS16"))
CATALOG.append(Form("psllw_i",  "mmx", "0F 71 /6 ib",    asm="psllw mm0,3",         expect=[0x0F, 0x71, 0xF0, 0x03], undef=0))
CATALOG.append(Form("psrad_i",  "mmx", "0F 72 /4 ib",    asm="psrad mm0,5",         expect=[0x0F, 0x72, 0xE0, 0x05], undef=0))
CATALOG.append(Form("emms_f",   "mmx", "0F 77",          asm="emms",                expect=[0x0F, 0x77], undef=0))   # simdr_2 (CSD1 은 c32x)
# ★MMX GPR 폼 (simd.dsl simdg_*) — 피연산자 하나가 GPR 이다.  드라이버가 EAX..EDI 를 시드(g_gin)하고 결과를 접는다
#   (g_gout · 저장은 시드 배열).  레지스터 번호를 바꾼 짝(`…2`)은 다른 집/자리를 태운다.
#   + 표에만 있던 빈자리: PSHUFW(reg·mem) · MOVNTQ(mem).
CATALOG.append(Form("movd_rg",   "mmx", "0F 6E /r",         asm="movd mm0,eax",          expect=[0x0F, 0x6E, 0xC0], undef=0))
CATALOG.append(Form("movd_rg2",  "mmx", "0F 6E /r",         asm="movd mm5,edi",          expect=[0x0F, 0x6E, 0xEF], undef=0))
CATALOG.append(Form("movd_gr",   "mmx", "0F 7E /r",         asm="movd eax,mm1",          expect=[0x0F, 0x7E, 0xC8], undef=0))
CATALOG.append(Form("movd_gr2",  "mmx", "0F 7E /r",         asm="movd esi,mm6",          expect=[0x0F, 0x7E, 0xF6], undef=0))
CATALOG.append(Form("movd_ld_m", "mmx", "0F 6E /r [d16]",   asm="movd mm2,[0x1234]",     undef=0, rnd=2, rnd_kind="RND_ABS16"))
CATALOG.append(Form("movd_st_m", "mmx", "0F 7E /r [d16]",   asm="movd [0x1234],mm3",     undef=0, rnd=2, rnd_kind="RND_ABS16"))
CATALOG.append(Form("pinsrw_r",  "mmx", "0F C4 /r ib",      asm="pinsrw mm0,eax,2",      expect=[0x0F, 0xC4, 0xC0, 0x02], undef=0))
CATALOG.append(Form("pinsrw_r2", "mmx", "0F C4 /r ib",      asm="pinsrw mm7,edx,3",      expect=[0x0F, 0xC4, 0xFA, 0x03], undef=0))
CATALOG.append(Form("pinsrw_m",  "mmx", "0F C4 /r [d16] ib",asm="pinsrw mm1,[0x1234],0", undef=0, rnd=3, rnd_kind="RND_ABS16"))
CATALOG.append(Form("pextrw",    "mmx", "0F C5 /r ib",      asm="pextrw eax,mm1,3",      expect=[0x0F, 0xC5, 0xC1, 0x03], undef=0))
CATALOG.append(Form("pextrw2",   "mmx", "0F C5 /r ib",      asm="pextrw edi,mm4,1",      expect=[0x0F, 0xC5, 0xFC, 0x01], undef=0))
CATALOG.append(Form("pmovmskb",  "mmx", "0F D7 /r",         asm="pmovmskb ecx,mm2",      expect=[0x0F, 0xD7, 0xCA], undef=0))
CATALOG.append(Form("pshufw_r",  "mmx", "0F 70 /r ib",      asm="pshufw mm0,mm1,0x1b",   expect=[0x0F, 0x70, 0xC1, 0x1B], undef=0))
CATALOG.append(Form("pshufw_m",  "mmx", "0F 70 /r [d16] ib",asm="pshufw mm3,[0x1234],0", undef=0, rnd=3, rnd_kind="RND_ABS16"))
CATALOG.append(Form("movntq_m",  "mmx", "0F E7 /r [d16]",   asm="movntq [0x1234],mm2",   undef=0, rnd=2, rnd_kind="RND_ABS16"))


# ===== CLS_SSE (tcpusse.com): SSE/SSE2 (reg-reg, [pfx] 0F xx C1 [ib]) =====
# (mnemonic, mandatory-prefix byte or None, two-byte opcode, has_imm8).  All
# forms are xmm0,xmm1 (result lands in an XMM register, captured by FXSAVE).
# Forms whose result is an EFLAGS/GPR (comiss/ucomiss/movmskps/cvt*2si) or that
# take an imm8 shift count (psllw xmm,imm) are deferred to a later sub-batch.
_SSE = [
    # ---- packed single (no mandatory prefix) ----
    ("addps", None, 0x58, 0), ("mulps", None, 0x59, 0), ("subps", None, 0x5C, 0),
    ("divps", None, 0x5E, 0), ("minps", None, 0x5D, 0), ("maxps", None, 0x5F, 0),
    ("sqrtps", None, 0x51, 0), ("rcpps", None, 0x53, 0), ("rsqrtps", None, 0x52, 0),
    ("andps", None, 0x54, 0), ("andnps", None, 0x55, 0), ("orps", None, 0x56, 0),
    ("xorps", None, 0x57, 0), ("unpcklps", None, 0x14, 0), ("unpckhps", None, 0x15, 0),
    ("cvtps2pd", None, 0x5A, 0), ("cvtdq2ps", None, 0x5B, 0),
    ("movaps", None, 0x28, 0), ("movups", None, 0x10, 0),
    ("shufps", None, 0xC6, 1), ("cmpps", None, 0xC2, 1),
    # ---- scalar single (F3) ----
    ("addss", 0xF3, 0x58, 0), ("mulss", 0xF3, 0x59, 0), ("subss", 0xF3, 0x5C, 0),
    ("divss", 0xF3, 0x5E, 0), ("minss", 0xF3, 0x5D, 0), ("maxss", 0xF3, 0x5F, 0),
    ("sqrtss", 0xF3, 0x51, 0), ("rcpss", 0xF3, 0x53, 0), ("rsqrtss", 0xF3, 0x52, 0),
    ("cvtss2sd", 0xF3, 0x5A, 0), ("cvttps2dq", 0xF3, 0x5B, 0),
    ("cmpss", 0xF3, 0xC2, 1), ("pshufhw", 0xF3, 0x70, 1),
    # ---- packed double (66) ----
    ("addpd", 0x66, 0x58, 0), ("mulpd", 0x66, 0x59, 0), ("subpd", 0x66, 0x5C, 0),
    ("divpd", 0x66, 0x5E, 0), ("minpd", 0x66, 0x5D, 0), ("maxpd", 0x66, 0x5F, 0),
    ("sqrtpd", 0x66, 0x51, 0), ("andpd", 0x66, 0x54, 0), ("andnpd", 0x66, 0x55, 0),
    ("orpd", 0x66, 0x56, 0), ("xorpd", 0x66, 0x57, 0),
    ("unpcklpd", 0x66, 0x14, 0), ("unpckhpd", 0x66, 0x15, 0),
    ("cvtpd2ps", 0x66, 0x5A, 0), ("cvtps2dq", 0x66, 0x5B, 0), ("cvttpd2dq", 0x66, 0xE6, 0),
    ("movapd", 0x66, 0x28, 0), ("movupd", 0x66, 0x10, 0),
    ("shufpd", 0x66, 0xC6, 1), ("cmppd", 0x66, 0xC2, 1),
    # ---- scalar double (F2) ----
    ("addsd", 0xF2, 0x58, 0), ("mulsd", 0xF2, 0x59, 0), ("subsd", 0xF2, 0x5C, 0),
    ("divsd", 0xF2, 0x5E, 0), ("minsd", 0xF2, 0x5D, 0), ("maxsd", 0xF2, 0x5F, 0),
    ("sqrtsd", 0xF2, 0x51, 0), ("cvtsd2ss", 0xF2, 0x5A, 0), ("cvtpd2dq", 0xF2, 0xE6, 0),
    ("cmpsd", 0xF2, 0xC2, 1), ("pshuflw", 0xF2, 0x70, 1),
    # ---- SSE2 packed integer (66) ----
    ("paddb", 0x66, 0xFC, 0), ("paddw", 0x66, 0xFD, 0), ("paddd", 0x66, 0xFE, 0),
    ("paddq", 0x66, 0xD4, 0), ("psubb", 0x66, 0xF8, 0), ("psubw", 0x66, 0xF9, 0),
    ("psubd", 0x66, 0xFA, 0), ("psubq", 0x66, 0xFB, 0),
    ("paddsb", 0x66, 0xEC, 0), ("paddsw", 0x66, 0xED, 0), ("paddusb", 0x66, 0xDC, 0),
    ("paddusw", 0x66, 0xDD, 0), ("psubsb", 0x66, 0xE8, 0), ("psubsw", 0x66, 0xE9, 0),
    ("psubusb", 0x66, 0xD8, 0), ("psubusw", 0x66, 0xD9, 0),
    ("pand", 0x66, 0xDB, 0), ("pandn", 0x66, 0xDF, 0), ("por", 0x66, 0xEB, 0),
    ("pxor", 0x66, 0xEF, 0),
    ("pcmpeqb", 0x66, 0x74, 0), ("pcmpeqw", 0x66, 0x75, 0), ("pcmpeqd", 0x66, 0x76, 0),
    ("pcmpgtb", 0x66, 0x64, 0), ("pcmpgtw", 0x66, 0x65, 0), ("pcmpgtd", 0x66, 0x66, 0),
    ("psllw", 0x66, 0xF1, 0), ("pslld", 0x66, 0xF2, 0), ("psllq", 0x66, 0xF3, 0),
    ("psrlw", 0x66, 0xD1, 0), ("psrld", 0x66, 0xD2, 0), ("psrlq", 0x66, 0xD3, 0),
    ("psraw", 0x66, 0xE1, 0), ("psrad", 0x66, 0xE2, 0),
    ("pmullw", 0x66, 0xD5, 0), ("pmulhw", 0x66, 0xE5, 0), ("pmulhuw", 0x66, 0xE4, 0),
    ("pmaddwd", 0x66, 0xF5, 0), ("pmuludq", 0x66, 0xF4, 0),
    ("punpcklbw", 0x66, 0x60, 0), ("punpcklwd", 0x66, 0x61, 0), ("punpckldq", 0x66, 0x62, 0),
    ("punpcklqdq", 0x66, 0x6C, 0), ("punpckhbw", 0x66, 0x68, 0), ("punpckhwd", 0x66, 0x69, 0),
    ("punpckhdq", 0x66, 0x6A, 0), ("punpckhqdq", 0x66, 0x6D, 0),
    ("packsswb", 0x66, 0x63, 0), ("packuswb", 0x66, 0x67, 0), ("packssdw", 0x66, 0x6B, 0),
    ("pminub", 0x66, 0xDA, 0), ("pmaxub", 0x66, 0xDE, 0), ("pminsw", 0x66, 0xEA, 0),
    ("pmaxsw", 0x66, 0xEE, 0), ("pavgb", 0x66, 0xE0, 0), ("pavgw", 0x66, 0xE3, 0),
    ("psadbw", 0x66, 0xF6, 0), ("pshufd", 0x66, 0x70, 1),
]
for _nm, _pfx, _op, _imm in _SSE:
    _exp = ([_pfx] if _pfx is not None else []) + [0x0F, _op, 0xC1] + ([0x00] if _imm else [])
    _enc = ("%02X " % _pfx if _pfx is not None else "") + "0F %02X /r" % _op
    _asm = ("%s xmm0,xmm1,0" if _imm else "%s xmm0,xmm1") % _nm
    CATALOG.append(Form(_nm, "sse", _enc, asm=_asm, expect=_exp, undef=0))
# ★mem 폼·imm8 폼 (스칼라·팩 mem · imm8).  [disp16] 은 RND_ABS16 이
#   16 정렬된 시드 주소로 채운다 (정렬 요구 폼).  imm8 이 뒤따르는 폼은 rnd=3 — 셋째 바이트(주소의 >>16 = 0)가
#   imm8 자리로 들어가 0 이 된다 (EQ / 셔플 0).
CATALOG.append(Form("addps_m",  "sse", "0F 58 /r [d16]",    asm="addps xmm0,[0x1234]",     undef=0, rnd=2, rnd_kind="RND_ABS16"))
CATALOG.append(Form("movups_st_m","sse","0F 11 /r [d16]",   asm="movups [0x1234],xmm0",    undef=0, rnd=2, rnd_kind="RND_ABS16"))
CATALOG.append(Form("paddb_x_m","sse", "66 0F FC /r [d16]", asm="paddb xmm0,[0x1234]",     undef=0, rnd=2, rnd_kind="RND_ABS16"))
CATALOG.append(Form("addss_m",  "sse", "F3 0F 58 /r [d16]", asm="addss xmm0,[0x1234]",     undef=0, rnd=2, rnd_kind="RND_ABS16"))
CATALOG.append(Form("cmpps_m",  "sse", "0F C2 /r [d16] ib", asm="cmpps xmm0,[0x1234],0",   undef=0, rnd=3, rnd_kind="RND_ABS16"))
CATALOG.append(Form("pshufd_m", "sse", "66 0F 70 /r [d16] ib", asm="pshufd xmm0,[0x1234],0", undef=0, rnd=3, rnd_kind="RND_ABS16"))
CATALOG.append(Form("psllw_x_i","sse", "66 0F 71 /6 ib",    asm="psllw xmm0,3",            expect=[0x66, 0x0F, 0x71, 0xF0, 0x03], undef=0))
# ── §c2-fill / §c2-gpr / §c2-flags / §c2-mxcsr / §c2-nop (DESIGN-P4-CLASS C2) — VM 잎이던 SSE2 빈 곳.
#   reg 폼은 C1 (reg = 0 · rm = 1): xmm0/mm0/eax/ecx · xmm1/mm1.  ★GPR 칸은 16 비트 코드에서도 r32 다 (SSE 의 GPR 피연산자는
#   operand-size 를 안 따른다) — nasm 의 66 해석이 모호해 바이트를 직접 적는다 (raw · raw32 = 같은 바이트: ModRM 이 레지스터라
#   주소 크기와 무관).  원천 = 프롤로그가 시드한 XMM0-7 · MM0-7 · EAX · ECX.  결과 = FXSAVE 이미지 (XMM · MM · MXCSR) + EAX · ECX · EFLAGS.
_SSE2_RAW = [
    ("movdqa",     [0x66, 0x0F, 0x6F, 0xC1]), ("movdqu",    [0xF3, 0x0F, 0x6F, 0xC1]),
    ("cvtpi2ps",   [0x0F, 0x2A, 0xC1]),       ("cvtpi2pd",  [0x66, 0x0F, 0x2A, 0xC1]),
    ("cvtps2pi",   [0x0F, 0x2D, 0xC1]),       ("cvttps2pi", [0x0F, 0x2C, 0xC1]),
    ("cvtpd2pi",   [0x66, 0x0F, 0x2D, 0xC1]), ("cvttpd2pi", [0x66, 0x0F, 0x2C, 0xC1]),
    ("movq2dq",    [0xF3, 0x0F, 0xD6, 0xC1]), ("movdq2q",   [0xF2, 0x0F, 0xD6, 0xC1]),
    # GPR 칸
    ("movd_x_r",   [0x66, 0x0F, 0x6E, 0xC1]), ("movd_r_x",  [0x66, 0x0F, 0x7E, 0xC1]),
    ("pinsrw_x",   [0x66, 0x0F, 0xC4, 0xC1, 0x03]), ("pextrw_x", [0x66, 0x0F, 0xC5, 0xC1, 0x05]),
    ("pmovmskb_x", [0x66, 0x0F, 0xD7, 0xC1]),
    ("movmskps",   [0x0F, 0x50, 0xC1]),       ("movmskpd",  [0x66, 0x0F, 0x50, 0xC1]),
    ("cvtsi2ss",   [0xF3, 0x0F, 0x2A, 0xC1]), ("cvtsi2sd",  [0xF2, 0x0F, 0x2A, 0xC1]),
    ("cvtss2si",   [0xF3, 0x0F, 0x2D, 0xC1]), ("cvttss2si", [0xF3, 0x0F, 0x2C, 0xC1]),
    ("cvtsd2si",   [0xF2, 0x0F, 0x2D, 0xC1]), ("cvttsd2si", [0xF2, 0x0F, 0x2C, 0xC1]),
    # EFLAGS
    ("comiss",     [0x0F, 0x2F, 0xC1]),       ("ucomiss",   [0x0F, 0x2E, 0xC1]),
    ("comisd",     [0x66, 0x0F, 0x2F, 0xC1]), ("ucomisd",   [0x66, 0x0F, 0x2E, 0xC1]),
    # 효과 없음 (NOP 으로 낸다)
    ("sfence",     [0x0F, 0xAE, 0xF8]), ("lfence", [0x0F, 0xAE, 0xE8]), ("mfence", [0x0F, 0xAE, 0xF0]),
]
for _nm, _b in _SSE2_RAW:
    CATALOG.append(Form(_nm, "sse", " ".join("%02X" % x for x in _b), raw=_b, raw32=_b, undef=0))
_SSE2_MEM = [   # (tag, asm, rnd)  — [d16] = 16 정렬된 시드 주소 · imm8 폼은 rnd=3 (imm8 = 0)
    ("movdqa_m",    "movdqa xmm0,[0x1234]", 2),   ("movdqa_st_m", "movdqa [0x1234],xmm0", 2),
    ("movdqu_m",    "movdqu xmm0,[0x1234]", 2),   ("movdqu_st_m", "movdqu [0x1234],xmm0", 2),
    ("movntdq_m",   "movntdq [0x1234],xmm0", 2),  ("movntps_m",   "movntps [0x1234],xmm0", 2),
    ("movntpd_m",   "movntpd [0x1234],xmm0", 2),
    ("movd_x_m",    "movd xmm0,[0x1234]", 2),     ("movd_m_x",    "movd [0x1234],xmm0", 2),
    ("pinsrw_x_m",  "pinsrw xmm0,[0x1234],0", 3),
    ("cvtpi2ps_m",  "cvtpi2ps xmm0,[0x1234]", 2), ("cvtpd2pi_m",  "cvtpd2pi mm0,[0x1234]", 2),
    ("cvtsi2ss_m",  "cvtsi2ss xmm0,dword [0x1234]", 2), ("cvtsi2sd_m", "cvtsi2sd xmm0,dword [0x1234]", 2),
    ("cvtss2si_m",  "cvtss2si eax,dword [0x1234]", 2),  ("cvttsd2si_m", "cvttsd2si eax,qword [0x1234]", 2),
    ("comiss_m",    "comiss xmm0,[0x1234]", 2),   ("ucomisd_m",   "ucomisd xmm0,[0x1234]", 2),
    ("stmxcsr_m",   "stmxcsr [0x1234]", 2),
    ("prefetchnta_m", "prefetchnta [0x1234]", 2), ("prefetcht0_m", "prefetcht0 [0x1234]", 2),
]
for _nm, _a, _r in _SSE2_MEM:
    CATALOG.append(Form(_nm, "sse", _a, asm=_a, undef=0, rnd=_r, rnd_kind="RND_ABS16"))


# ===== CLS_FPX (tcpufpx.com): x87 integer-bridge ops =====
# Memory operands use [bx] (the engine sets BX = &g_iscratch) so the template is
# position-independent; FCMOVcc/FCOMI use ST0,ST1.  (tag, asm, expect bytes).
_FPX = [
    # FILD / FIST / FISTP  (integer <-> FPU, via [bx])
    ("fild_m16",  "fild word [bx]",   [0xDF, 0x07]),
    ("fild_m32",  "fild dword [bx]",  [0xDB, 0x07]),
    ("fild_m64",  "fild qword [bx]",  [0xDF, 0x2F]),
    ("fist_m16",  "fist word [bx]",   [0xDF, 0x17]),
    ("fist_m32",  "fist dword [bx]",  [0xDB, 0x17]),
    ("fistp_m16", "fistp word [bx]",  [0xDF, 0x1F]),
    ("fistp_m32", "fistp dword [bx]", [0xDB, 0x1F]),
    ("fistp_m64", "fistp qword [bx]", [0xDF, 0x3F]),
    # control word load/store (via [bx])
    ("fldcw",     "fldcw [bx]",       [0xD9, 0x2F]),
    ("fnstcw",    "fnstcw [bx]",      [0xD9, 0x3F]),
    # ★★상태워드 저장 — 자리가 «둘» 이다 (메모리 · AX).  `fnstsw` 를 태우는 폼은
    #   이 스위트에서 이 두 줄뿐이다 — FNSTCW 가 있다고 「x87 제어는 문다」로
    #   읽지 않는다.
    ("fnstsw_m16", "fnstsw [bx]",     [0xDD, 0x3F]),
    ("fnstsw_ax",  "fnstsw ax",       [0xDF, 0xE0]),
    # ★제어 둘 — 이것들도 이 스위트의 이 줄들만 태운다.
    #   `fnclex` 는 SW 의 예외 비트를 지우고, `fwait` 은 보류된 오류를 «여기서»
    #   보고한다.  ★CW 는 하니스가 마스크된 값으로 두므로 이 장면에서 ES 가 서지
    #   않는다 — 즉 FWAIT 은 게이트 경로(진행)를 태운다.
    ("fnclex",    "fnclex",           [0xDB, 0xE2]),
    ("fwait",     "fwait",            [0x9B]),
    # ★FNINIT — CW/SW/TW 를 초기값으로
    #   되돌리므로 이 스위트가 CW 를 마스크로 두는 전제와도 맞는다.
    ("fninit",    "fninit",           [0xDB, 0xE3]),
    # ★wait 접두 폼 — `9B` 뒤에 x87 이스케이프가 붙은 것 (FINIT = 9B DB E3, FCLEX =
    #   9B DB E2).  우리 디코더는 `9B` 를 따로 읽어 두 명령이다.
    ("finit",     "finit",            [0x9B, 0xDB, 0xE3]),
    ("fclex",     "fclex",            [0x9B, 0xDB, 0xE2]),
    # FCMOVcc st0,st1 (gated by integer EFLAGS)
    ("fcmovb",    "fcmovb st0,st1",   [0xDA, 0xC1]),
    ("fcmove",    "fcmove st0,st1",   [0xDA, 0xC9]),
    ("fcmovbe",   "fcmovbe st0,st1",  [0xDA, 0xD1]),
    ("fcmovu",    "fcmovu st0,st1",   [0xDA, 0xD9]),
    ("fcmovnb",   "fcmovnb st0,st1",  [0xDB, 0xC1]),
    ("fcmovne",   "fcmovne st0,st1",  [0xDB, 0xC9]),
    ("fcmovnbe",  "fcmovnbe st0,st1", [0xDB, 0xD1]),
    ("fcmovnu",   "fcmovnu st0,st1",  [0xDB, 0xD9]),
    # FCOMI family (compare -> integer EFLAGS)
    ("fcomi",     "fcomi st0,st1",    [0xDB, 0xF1]),
    ("fcomip",    "fcomip st0,st1",   [0xDF, 0xF1]),
    ("fucomi",    "fucomi st0,st1",   [0xDB, 0xE9]),
    ("fucomip",   "fucomip st0,st1",  [0xDF, 0xE9]),
]
for _tag, _asm, _exp in _FPX:
    CATALOG.append(Form(_tag, "fpx", _asm, asm=_asm, expect=_exp, undef=0,
                        mn=_asm.split()[0]))

# ── ★★env 저장·적재 폼 ──────────────────────────────────────────────────────
# FNSTENV/FNSAVE 는 CW/SW/TW 에 더해 **FIP/FCS/FOP/FDP/FDS 를 게스트 포맷으로 조립**
# 한다 — 64비트 호스트가 그 내부 레지스터를 기록도 round-trip 도 안 하므로 우리가
# 든 그림자(§x87-ptr)가 그 자리에 들어간다.  ∴ 이 넷이 그 그림자의 **소비자 쪽**
# 채널이다 («기록» 쪽은 x87 op 마다 그림자를 적는 자리다).
# ★16비트/32비트 «리얼» 포맷 둘 다 든다 (0x66 이 포맷을 고른다).  PM 포맷은 PM
#   하니스가 필요해 여기 없다 — 적어 둔다.
# ★출력 창이 크다 (o32 FNSAVE = 108 B) → `g_iscratch` 가 그만큼 넓어졌다.
# ★적재 폼은 **[bx+16]** 을 읽는다 — 정수 창(0..7, FILD/FIST 가 경계값으로 씨드한다)과
#   겹치지 않게 자리를 나눴다.  하니스가 그 창(16..123)을 케이스마다 «그럴듯한 env» 로
#   씨드한다: CW 자리만 마스크된 값으로 고정하고(언마스크 토글이 케이스마다 블록 캐시를
#   비우는 것을 막는다) 나머지는 난수.
_FPXENV = [
    ("fnstenv",   [0xD9, 0x37],              "fnstenv"),
    ("fnstenv32", [0x66, 0xD9, 0x37],        "fnstenv"),
    ("fnsave",    [0xDD, 0x37],              "fnsave"),
    ("fnsave32",  [0x66, 0xDD, 0x37],        "fnsave"),
    ("fldenv",    [0xD9, 0x67, 0x10],        "fldenv"),
    ("fldenv32",  [0x66, 0xD9, 0x67, 0x10],  "fldenv"),
    ("frstor",    [0xDD, 0x67, 0x10],        "frstor"),
    ("frstor32",  [0x66, 0xDD, 0x67, 0x10],  "frstor"),
]
for _tag, _raw, _mn in _FPXENV:
    # ★nosweep: env 저장은 x87 의 **내부 포인터 레지스터**를 메모리에 내놓는데, 스윕의
    #   HV 레그는 스냅샷에서 한 명령만 재생하므로 그 레지스터를 «가질 길이 없다»
    #   (우리 fxsave 이미지가 그것을 나르지 못한다 — jit/fpu.c 머리말).  실측:
    #   `mis=32`, 전부 `sec=memory` 의 **피연산자 포인터 워드**.  체크섬(전 프로그램)은
    #   26 폼 전부 바이트 일치이므로 우리 쪽이 옳다.
    # ★CS.D=1 쌍: 0x66 의 뜻이 뒤집히고(16 비트 env 폼에 66 이 «붙고» 32 비트 폼은 «잃는다»)
    #   [bx] 는 0x67 로 16 비트 주소 그대로.
    _raw32 = [0x67] + ([b for b in _raw if b != 0x66] if 0x66 in _raw else [0x66] + _raw)
    CATALOG.append(Form(_tag, "fpx", " ".join("%02X" % b for b in _raw),
                        raw=_raw, raw32=_raw32, undef=0, mn=_mn, nosweep=1))


# ===== CLS_PM16 (tcpupm16.com): protected-mode descriptor queries =====
# Run in PM16 against a GDT seeded with all 256 access-byte values x varied RPL.
# These do NOT fault on bad selectors (they clear ZF), so no fault capture is
# needed.  Inputs: selector in BX (and AX for ARPL); outputs: AX/BX + ZF.
_PM16 = [
    ("lar",  "lar ax,bx",   [0x0F, 0x02, 0xC3]),
    ("lsl",  "lsl ax,bx",   [0x0F, 0x03, 0xC3]),
    ("verr", "verr bx",     [0x0F, 0x00, 0xE3]),
    ("verw", "verw bx",     [0x0F, 0x00, 0xEB]),
    ("arpl", "arpl bx,ax",  [0x63, 0xC3]),
    ("sldt", "sldt ax",     [0x0F, 0x00, 0xC0]),
    ("str",  "str ax",      [0x0F, 0x00, 0xC8]),
    ("smsw", "smsw ax",     [0x0F, 0x01, 0xE0]),
]
for _tag, _asm, _exp in _PM16:
    CATALOG.append(Form(_tag, "pm16", _asm, asm=_asm, expect=_exp, undef=0,
                        mn=_asm.split()[0]))


# ===== CLS_PMF (tcpupmf.com): PM segment-load faults =====
# Load ES/FS/GS (never DS/SS/CS) from a swept selector; bad selectors raise
# #GP/#NP/#SS captured by the PM IDT handler.  LxS use [si] (= &g_farptr).
_PMF = [
    ("mov_es", "mov es,bx",    [0x8E, 0xC3]),
    ("mov_fs", "mov fs,bx",    [0x8E, 0xE3]),
    ("mov_gs", "mov gs,bx",    [0x8E, 0xEB]),
    ("les",    "les bx,[si]",  [0xC4, 0x1C]),
    ("lfs",    "lfs bx,[si]",  [0x0F, 0xB4, 0x1C]),
    ("lgs",    "lgs bx,[si]",  [0x0F, 0xB5, 0x1C]),
]
for _tag, _asm, _exp in _PMF:
    CATALOG.append(Form(_tag, "pmf", _asm, asm=_asm, expect=_exp, undef=0,
                        mn=_asm.split()[0]))
# ★§x87-silicon-trap (2026-09-12) — PM 의 **#MF**.  이 스위트에 x87 폴트가 하나도 없었다.
#   언마스크 ZE 로 1/0 → ES 보류 → 다음 waiting op(`fadd`)에서 #MF(16, 오류코드 없음)가
#   PM IDT 로 와야 한다.  JIT 레그에서는 실리콘 #MF → SIGFPE → 핸들러가 `k` 로 바일 →
#   디스패처가 IDT 16 으로 배달.  골든(VM) 레그는 KVM 게스트가 직접 받는다.
#   ★`fninit` 이 앞에 있어 앞 케이스가 남긴 ES 가 이 폼의 `fldcw` 를 못 문다.
#   짝인 `mf_masked` 는 같은 나눗셈을 마스크로 — 폴트 없음(vec=FFFF)이 대조군이다.
#   ★★**CR0.NE 를 세운다** — 하니스는 PE 만 세우고 NE 는 SeaBIOS 가 남긴 0 이다.  NE=0 의
#     x87 오류는 #MF 가 아니라 FERR#/IRQ13 인데 KVM 골든 레그는 그것을 모델하지 않아
#     waiting op 에서 **영영 멈춘다** (골든 레그가 폼 하나도 못 찍는다).
#     NE=1 이 32 비트 OS 전부의 설정이고 우리 소프트웨어 축이 배달하는 그 의미론이다.
#   ★`nosweep` — 언마스크 예외에서 실리콘은 FOP/FIP/**FCS** 를 기록하는데, 64 비트 실리콘은
#     FCS/FDS 를 **0 으로** 둔다(deprecation) 반면 우리 그림자는 90 년대 실리콘처럼 CS 를
#     적는다 (86Box 도 그렇다).  그 워드 하나에서 HV 는 이 축의 오라클이 아니다
#     — env 폼과 같은 이유로 스윕에서 뺀다.  판정은 CKSUM(VM 골든 ↔ JIT)이다.
_MF_PRE = "mov eax, cr0\nor al, 0x20\nmov cr0, eax\nfninit\n"
CATALOG.append(Form("mf_div0", "pmf", "unmasked ZE → #MF at next waiting op (CR0.NE=1)", mn="fadd",
                    asm=_MF_PRE + "push word 0x037b\nmov bx, sp\nfldcw [bx]\nadd sp, 2\n"
                        "fld1\nfldz\nfdivp st1, st0\nfadd st0, st0\nfnclex", undef=0, nosweep=1))
CATALOG.append(Form("mf_masked", "pmf", "masked ZE → no fault (CR0.NE=1)", mn="fadd",
                    asm=_MF_PRE + "push word 0x037f\nmov bx, sp\nfldcw [bx]\nadd sp, 2\n"
                        "fld1\nfldz\nfdivp st1, st0\nfadd st0, st0\nfnclex", undef=0))


# ===== CLS_PMC (tcpupmc.com): PM far control transfer (CS via descriptor) =====
# Far CALL/JMP through [si] (= &g_farptr = target offset:selector); a valid code
# target transfers to a trampoline (marker=1) and recovers, a bad one #GP/#NPs.
_PMC = [
    ("call_far", "call far [si]", [0xFF, 0x1C]),
    ("jmp_far",  "jmp far [si]",  [0xFF, 0x2C]),
    # 32-bit operand far CALL (66 FF /3): m16:32 target (32-bit offset + 16-bit
    # selector), pushes CS:EIP as dwords.  The Doom DOS4GW per-frame dispatch
    # `call far [eax+disp]` (@170:1835e5).  Engine uses a 32-bit RETF tramp +
    # the m16:32 farptr layout.  Same-priv (jit's PM far-call coverage).
    ("call_far32", "o32 call far [si]", [0x66, 0xFF, 0x1C]),
    # PM far RET: the template BUILDS the frame (push selector, then offset)
    # and RETFs through it; recovery is the JMP trampoline (stack-independent)
    # and the engine's saved-SP epilogue rebalances the leftover frame when
    # the RETF faults (frame stays pushed — restart semantics).
    ("retf_16",
     "push word [si+2]\npush word [si]\nretf",
     [0xFF, 0x74, 0x02, 0xFF, 0x34, 0xCB]),
    # 32-bit operand form (66 CB): EIP+CS popped as dwords, CS = the low word
    # (high half discarded — Bochs return_protected os32L).  The Doom DOS4GW
    # dispatch retfd (gap census sites 80:c38 / 70:532b).
    ("retfd_32",
     "movzx eax, word [si+2]\npush eax\nmovzx eax, word [si]\npush eax\nretfd",
     [0x66, 0x0F, 0xB7, 0x44, 0x02, 0x66, 0x50,
      0x66, 0x0F, 0xB7, 0x04, 0x66, 0x50, 0x66, 0xCB]),
    # retfd through a B=1 (32-bit) stack segment — SS := GDT[3] data32; the
    # engine prologue re-normalizes SS to data16 at every case entry.
    ("retfd_ss32",
     "mov ax, 0x18\nmov ss, ax\n"
     "movzx eax, word [si+2]\npush eax\nmovzx eax, word [si]\npush eax\nretfd",
     [0xB8, 0x18, 0x00, 0x8E, 0xD0,
      0x66, 0x0F, 0xB7, 0x44, 0x02, 0x66, 0x50,
      0x66, 0x0F, 0xB7, 0x04, 0x66, 0x50, 0x66, 0xCB]),
    # (LSS lives in the live-Doom validation, not here: the SS member's fault
    # classification is deliberately deferred to the VM — load_seg_protected_ex
    # drops the SS fault rules — so a full CS-selector sweep through it would
    # halt pure-jit TEST mode on every invalid-SS case.  It's a thin wrapper
    # over the LES/LFS/LGS family already covered by pmf.)
    # CLTS — set CR0.TS via LMSW (bit3 IS loadable by LMSW), CLTS, read back
    # with SMSW, mask to TS: AX==0 iff CLTS cleared it.  The engine epilogue
    # records AX (g_out_ax) into the fold.  Doom DOS4GW gap site 170f:240.
    ("clts",
     "smsw ax\nor al,8\nlmsw ax\nclts\nsmsw ax\nand ax,8",
     [0x0F, 0x01, 0xE0, 0x0C, 0x08, 0x0F, 0x01, 0xF0,
      0x0F, 0x06, 0x0F, 0x01, 0xE0, 0x83, 0xE0, 0x08]),
]
for _tag, _asm, _exp in _PMC:
    CATALOG.append(Form(_tag, "pmc", _asm, asm=_asm, expect=_exp, undef=0,
                        mn=_asm.split()[0]))


# ===== CLS_V86 (tcpuv86.com): V86 IOPL-sensitive instructions =====
# Each is run in V86 at IOPL 0..3; <IOPL3 -> #GP, IOPL3 -> executes.  The engine
# wraps each with pushf;pop;store;int3, so tmpl is just the sensitive insn.
_V86 = [
    ("cli",    "cli",   [0xFA]),
    ("sti",    "sti",   [0xFB]),
    ("pushf",  "pushf", [0x9C]),
    ("popf",   "popf",  [0x9D]),
    ("int_03", "int 3", [0xCD, 0x03]),   # software interrupt -> IDT[3] (or #GP)
    ("int_05", "int 5", [0xCD, 0x05]),
    ("iret",   "iret",  [0xCF]),         # engine builds a return frame around it
    # CPL0-only privileged insns: in V86 (CPL3) they #GP(0) at EVERY IOPL (not
    # IOPL-gated), delivered in-jit to the monitor's #GP bounce (vec 13).
    ("hlt",    "hlt",    [0xF4]),
    ("wbinvd", "wbinvd", [0x0F, 0x09]),
    ("invd",   "invd",   [0x0F, 0x08]),
    # tf_* — single-step (TF=1) forms: the harness runs ONE case at IOPL3|IF|TF, so
    # every V86 instruction traps #DB (vec 1) to the re-entrant handler that o32-irets
    # back, stepping the body to its terminal INT3.  Exercises the V86 #DB deliver/
    # return SS:ESP cycle.  Body touches SP/BP so a corrupted deliver/return shows.
    # (Formerly also sparked an async IRQ mid-single-step to repro the PoP-derail case;
    # that was removed — async hardware-IRQ delivery is not a deterministic function of
    # the instruction stream and has no faithful HV golden [KVM #GPs on V86 async
    # injection], so it cannot be checked by the jit-vs-HV differential oracle.  The
    # nested-IRQ repro [bg_nest] was removed for the same reason; V86 async-IRQ delivery
    # needs a purpose-built check, not this deterministic instruction-correctness suite.)
    # seglim — V86 SEGMENT LIMIT.  A V86 segment's limit is architecturally 0xFFFF
    # (the CPU forces it on every V86 segment load), so an addr32-override access
    # past 64K is #GP(0) at EVERY IOPL — it is a limit violation, not an IOPL gate.
    # ★This form exists because we had it wrong: the limit check keyed off
    # "is the base sel<<4" (true for real AND V86) instead of "may the limit be
    # ignored" (true for real only, where unreal mode depends on it).  V86 sailed
    # through with no check.  Bochs write_virtual_checks does not special-case
    # v8086 either — it just tests the cached limit.
    #   67 A1 00 00 01 00 = mov ax,[dword 0x00010000]   (DS, offset 65536 > limit)
    ("seglim", "a32 mov ax,[0x00010000]", [0x67, 0xA1, 0x00, 0x00, 0x01, 0x00]),
    ("tf_pushpop", "nop\npush ax\npush bp\nmov bp,sp\npop bp\npop ax",
     [0x90, 0x50, 0x55, 0x89, 0xE5, 0x5D, 0x58]),
]
for _tag, _asm, _exp in _V86:
    CATALOG.append(Form(_tag, "v86", _asm, asm=_asm, expect=_exp, undef=0,
                        mn=_asm.split()[0]))


# ===== CLS_PF (tcpupf.com): page-fault behaviour =====
# Read/write a test page (via [bx]) whose PTE flag byte is swept 0..255 with
# paging + CR0.WP on; capture #PF vector + error code + CR2.
_PF = [
    ("read",  "mov al,[bx]", [0x8A, 0x07]),
    ("write", "mov [bx],al", [0x88, 0x07]),
]
for _tag, _asm, _exp in _PF:
    CATALOG.append(Form(_tag, "pf", _asm, asm=_asm, expect=_exp, undef=0, mn="mov"))


# ---- ★DSL 유도 카탈로그 ------------------------------------------------------------
# 고정 목록(tools/dslcover_forms.py)의 폼을 int/mem/ctl/str/stk 클래스에 «덧붙인다».
# 태그는 `d_<족>_<첨자>`.  손 폼은 그대로다.
# 같은 asm 을 어느 BITS 로 조립하든 특수화(w)가 같도록 크기를 명시했다.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_dslcover import dsl_forms   # noqa: E402
CATALOG += dsl_forms(Form)

# ---- nasm assembly ----------------------------------------------------------
# ★★BITS — 카탈로그를 «어느 코드 세그먼트» 에서 돌리나.
#   16 = 기본 (real · PM16 · V86 — 전부 CS.D=0).  32 = **CS.D=1 코드 세그먼트**
#   (`tcpuc32`).  같은 asm 을 `BITS 32` 로 조립하면 nasm 이 반대 접두사를 낸다 —
#   16 비트 레지스터 폼에 0x66, `[bx+si]` 류 16 비트 주소에 0x67 — 그것이 곧
#   「CS.D=1 에서 그 폼의 인코딩」이다.  ★`expect` 는 16 비트 인코딩의 단언이라
#   32 에서는 «검사하지 않고» 조립 결과를 그대로 쓴다 (주석에 바이트가 남는다).
#   ★`raw=` 폼은 16 비트 모드 바이트라 32 에서 뜻이 바뀐다(imm16/disp16 이 32 로
#   읽혀 명령열이 어긋난다) — 32 비트 쌍(`raw32=`)이 없으면 **뺀다** (조용히 넣지
#   않는다: 생성 로그에 적는다).
BITS = 16


def assemble(form):
    """Return the machine-code bytes for a form, verifying nasm output."""
    if form.raw is not None:
        return form.raw32 if (BITS != 16 and form.raw32 is not None) else form.raw
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "t.asm")
        out = os.path.join(d, "t.bin")
        # The 0x66 operand-size override for 32-bit forms is produced by nasm
        # itself when the asm uses the e-register form under BITS 16; no manual
        # prefix needed.  We just assemble what the catalog declares.
        body = form.asm32 if (BITS == 32 and form.asm32 is not None) else form.asm
        # ★RND_ABS16 폼(`[0x1234]` 절대 주소를 런타임에 두 바이트로 깁는다)은 BITS 32 에서 disp32 로
        #   조립되면 rnd_off(= 끝 두 바이트)가 **상위 절반**을 깁는다 — 주소가 쓰레기가 되어 두 레그가
        #   같은 #GP 를 내며 «통과» 하고 있었다 (c32m 의 abs 폼, 2026-09-13 발견).  `a16` 을 붙여
        #   16 비트 주소 폼(67 + disp16)으로 조립한다.
        if BITS == 32 and form.rnd_kind == "RND_ABS16" and form.asm32 is None:
            body = "\n".join(("a16 " + ln if "[0x1234]" in ln else ln) for ln in body.split("\n"))
        with open(src, "w") as f:
            f.write("BITS %d\n%s\n" % (BITS, body))
        r = subprocess.run(["nasm", "-f", "bin", src, "-o", out],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit(f"nasm failed for {form.tag} ({form.asm!r}):\n{r.stderr}")
        with open(out, "rb") as f:
            got = f.read()
    if form.expect is None or BITS != 16:   # snippet / BITS 32: nasm-computed bytes, no assertion
        return got
    if got != form.expect:
        raise SystemExit(
            f"ENCODING DRIFT for {form.tag}: nasm({form.asm!r}) = "
            f"{got.hex()} but catalog expect = {form.expect.hex()}.\n"
            "Update the catalog `expect` (or switch to raw=) deliberately.")
    return got


# ---- emit C include ---------------------------------------------------------
def emit(forms, out_path, cls):
    blob = bytearray()
    rows = []
    for form in forms:
        if BITS != 16 and form.raw is not None and form.raw32 is None:
            print("  [bits32] skip raw form %s (%s) — no 32-bit twin" % (form.tag, form.enc),
                  file=sys.stderr)
            continue
        b = assemble(form)
        off = len(blob)
        blob.extend(b)
        rows.append((form, off, len(b)))

    lines = []
    lines.append("/* GENERATED by tools/gen-testcpu.py --class %s%s — DO NOT EDIT. */"
                 % (cls, (" --bits %d" % BITS) if BITS != 16 else ""))
    lines.append("/* Each row: { tag, TPL_BLOB+offset, length, undef-flag-mask, rnd_off, rnd_sz, rnd_kind, nosweep }. */")
    lines.append("")
    lines.append("static const unsigned char TPL_BLOB[] = {")
    for form, off, length in rows:
        b = bytes(blob[off:off + length])
        lines.append("    %-28s /* %-6s %s */" % (
            ",".join("0x%02X" % x for x in b) + ",",
            form.tag, form.enc))
    lines.append("};")
    lines.append("")
    lines.append("static const test_t g_tests[] = {")
    for form, off, length in rows:
        rnd_sz  = form.rnd
        if rnd_sz > length:
            raise SystemExit(f"{form.tag}: rnd={rnd_sz} exceeds template length {length}")
        rnd_off = (length - rnd_sz) if rnd_sz else 0   # disp/imm is the trailing field
        lines.append('    { "%s", TPL_BLOB + %d, %d, %s, %d, %d, %s, %d },' % (
            form.tag, off, length, undef_expr(form.undef), rnd_off, rnd_sz,
            form.rnd_kind, form.nosweep))
    lines.append("};")
    lines.append("#define NTESTS (int)(sizeof(g_tests) / sizeof(g_tests[0]))")
    lines.append("")

    text = "\n".join(lines)
    with open(out_path, "w") as f:
        f.write(text)
    print("wrote %s (%d forms, %d template bytes)" % (out_path, len(rows), len(blob)),
          file=sys.stderr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--class", dest="cls", default="int",
                    help="engine class to emit (int|mem|ctrl|fpu)")
    ap.add_argument("--out", default=None,
                    help="output .inc path (default tools/tests/cpu/<mode>/testcpu_table[_<class>].inc)")
    ap.add_argument("--bits", type=int, default=16, choices=(16, 32),
                    help="code-segment default size the table runs under (32 = CS.D=1 driver)")
    # ★유도 폼(`d_*`, gen_dslcover)을 뺀 «손 폼만» 의 표 — tcpumemp 처럼 PM 폴트 부속이 큰
    #   드라이버가 tiny 모델 64 K 를 넘길 때.  유도 폼은 얇은 모드 드라이버(tcpup16m)가 든다.
    ap.add_argument("--no-dsl", action="store_true",
                    help="omit the DSL-derived forms (d_*) — hand-written catalog only")
    args = ap.parse_args()
    global BITS
    BITS = args.bits

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    # CPU verifier tables live under tools/tests/cpu/<mode>/, split by the guest
    # mode the class exercises (see the tools/tests reorg).  A new class must be
    # registered here so its default --out lands in the right mode folder; the
    # Makefile passes --out explicitly, so this only governs manual runs.
    CLASS_MODE = {
        "int": "real", "mem": "shared", "str": "real", "ctl": "real", "stk": "real",
        "fpu": "real", "mmx": "real", "sse": "real", "fpx": "real",
        "stk32": "pm", "pm16": "pm", "pmf": "pm", "pmc": "pm", "pf": "pm",
        "v86": "v86",
        "a32": "boundary",
    }
    mode = CLASS_MODE.get(args.cls, "real")
    fname = "testcpu_table.inc" if args.cls == "int" \
            else "testcpu_table_%s.inc" % args.cls
    out = args.out or os.path.join(root, "tools", "tests", "cpu", mode, fname)

    forms = [f for f in CATALOG if f.cls == args.cls
             and not (args.no_dsl and f.tag.startswith("d_"))]
    if not forms:
        raise SystemExit(f"no catalog forms for class {args.cls!r}")
    emit(forms, out, args.cls)


if __name__ == "__main__":
    main()
