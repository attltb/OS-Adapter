#!/usr/bin/env python3
"""
tools/testcpu-audit.py — blind-spot audit for the TESTCPU oracle.

The §5 "no blind spot" invariant (docs/cpu/DESIGN-TESTCPU-ORACLE.md): every
instruction the JIT ACTUALLY implements must have a test, or a wrong
handler can pass unnoticed.  This script cross-checks three mnemonic sets and
reports the differences:

  DENOMINATOR (era ISA): mnemonics Zydis classifies into an era-appropriate
      ISA set (8086 … Pentium + x87 + MMX + SSE/SSE2), parsed from
      third_party/zydis/src/Generated/InstructionDefinitions.inc.
  TESTED:      mnemonics the generator catalog (tools/gen-testcpu.py) exercises.
  IMPLEMENTED: mnemonics the JIT dispatches — parsed from jit.c's
      compile_handler() `case` labels, the g_optab custom-decode table, and the
      jit_allow_add() allowlist.

Reports:
  * IMPLEMENTED ∧ ¬TESTED  — BLIND SPOT (jit runs it, nothing verifies it).
                             The invariant drives this to empty as the catalog
                             grows; until then it is the verification work queue.
  * TESTED ∧ ¬IMPLEMENTED  — jit work queue (test exists, handler doesn't yet).
  * ERA ∧ ¬TESTED          — catalog gap (era instruction with no test at all).

NOTE on granularity: InstructionDefinitions.inc and jit's dispatch are both
MNEMONIC-keyed (no per-opcode bytes), so this audit proves mnemonic-level
coverage.  Per-ENCODING completeness (MOV 88/89/8A/8B/A0-A3/…, shift count
forms D0/D1/D2/D3/C0/C1, direction bit) is owned by the catalog's enc=/expect=
fields — see DESIGN §5 invariant (b).

Usage:
  tools/testcpu-audit.py [--strict]   # --strict: exit 1 if any blind spot
"""

import argparse
import importlib.util
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INSN_DEFS = os.path.join(ROOT, "third_party", "zydis", "src",
                         "Generated", "InstructionDefinitions.inc")
JIT_C = os.path.join(ROOT, "src", "guest", "jit.c")
GEN_PY = os.path.join(ROOT, "tools", "gen-testcpu.py")

# Era-appropriate ISA sets (user scope: 8086 → Pentium + x87 + MMX + SSE/SSE2).
ERA_ISA_SETS = {
    "I86", "I186", "I286REAL", "I286PROTECTED", "I386", "I486", "I486REAL",
    "PENTIUMREAL", "PENTIUMMMX", "X87", "CMOV", "FCMOV",
    "MMX", "SSE", "SSE2", "SSE2MMX", "SSEMXCSR", "SSE_PREFETCH",
}

# nasm mnemonics that map to a differently-spelled Zydis mnemonic, or that are
# pseudo-ops; extend as the catalog grows.
ASM_TO_ZYDIS = {
    # (none needed yet — add/sub/.../cdq all match ZYDIS_MNEMONIC_* names)
}


def load_catalog():
    spec = importlib.util.spec_from_file_location("gen_testcpu", GEN_PY)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.CATALOG


def tested_mnemonics(catalog):
    out = set()
    for form in catalog:
        if getattr(form, "mn", None):
            out.add(form.mn.upper())
            continue
        src = form.asm if form.asm is not None else (form.enc or "")
        words = src.strip().lower().split()
        while words and words[0] in ("rep", "repe", "repz", "repne", "repnz", "lock"):
            words.pop(0)   # the mnemonic is the string op, not the rep prefix
        if not words:
            continue
        first = words[0].upper()
        out.add(ASM_TO_ZYDIS.get(first, first))
    return out


def era_mnemonics():
    """Map of mnemonic -> set of ISA sets it appears in, filtered to era sets."""
    mn_isa = {}
    line_re = re.compile(r"ZYDIS_MNEMONIC_([A-Z0-9_]+)\b.*?ZYDIS_ISA_SET_([A-Z0-9_]+)")
    with open(INSN_DEFS) as f:
        for line in f:
            m = line_re.search(line)
            if not m:
                continue
            mn, isa = m.group(1), m.group(2)
            mn_isa.setdefault(mn, set()).add(isa)
    era = {mn for mn, sets in mn_isa.items() if sets & ERA_ISA_SETS}
    era.discard("INVALID")
    return era


def implemented_mnemonics():
    """Mnemonics the JIT dispatches: compile_handler() case labels +
    g_optab table entries + jit_allow_add() allowlist."""
    text = open(JIT_C).read()
    impl = set()
    # case ZYDIS_MNEMONIC_X:
    impl |= set(re.findall(r"case\s+ZYDIS_MNEMONIC_([A-Z0-9_]+)\s*:", text))
    # jit_allow_add(ZYDIS_MNEMONIC_X)
    impl |= set(re.findall(r"jit_allow_add\(\s*ZYDIS_MNEMONIC_([A-Z0-9_]+)\s*\)", text))
    # g_optab[...] = { ZYDIS_MNEMONIC_A, ZYDIS_MNEMONIC_B, ... }
    for m in re.finditer(r"\[0x[0-9A-Fa-f]+\]\s*=\s*\{([^}]*)\}", text):
        impl |= set(re.findall(r"ZYDIS_MNEMONIC_([A-Z0-9_]+)", m.group(1)))
    impl.discard("INVALID")
    return impl


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--strict", action="store_true",
                    help="exit 1 if the IMPLEMENTED-but-untested blind-spot set is non-empty")
    args = ap.parse_args()

    catalog = load_catalog()
    tested = tested_mnemonics(catalog)
    era = era_mnemonics()
    impl = implemented_mnemonics()

    blind = sorted(impl - tested)              # implemented but not tested
    work = sorted(tested - impl)               # tested but not implemented
    gap = sorted(era - tested)                 # era but not tested
    impl_non_era = sorted(impl - era)          # implemented outside era scope (informational)

    def show(title, items):
        print(f"\n== {title} ({len(items)}) ==")
        if items:
            # wrap into lines of ~10
            for i in range(0, len(items), 10):
                print("  " + " ".join(items[i:i + 10]))

    print(f"era mnemonics: {len(era)}   tested: {len(tested)}   implemented: {len(impl)}")
    show("BLIND SPOT — implemented but NOT tested (verification work queue)", blind)
    show("jit work queue — tested but NOT implemented", work)
    show("catalog gap — era ISA but NOT tested", gap)
    if impl_non_era:
        show("note: implemented but outside era scope (check classification)", impl_non_era)

    if args.strict and blind:
        print(f"\nSTRICT FAIL: {len(blind)} implemented mnemonics have no test")
        sys.exit(1)


if __name__ == "__main__":
    main()
