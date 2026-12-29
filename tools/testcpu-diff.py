#!/usr/bin/env python3
"""
tools/testcpu-diff.py — diff TESTCPU per-instruction checksums against goldens.

The TESTCPU oracle (docs/cpu/DESIGN-TESTCPU-ORACLE.md) emits one
"[testcpu] <tag> cksum=<hex>" line per instruction form to debug port 0xE9
(captured in a session host.log).  The golden checksums are the values produced
when the snapshot is resumed under the NATIVE HYPERVISOR (ground truth, stored
in tools/tests/cpu/<mode>/golden/testcpu[-<class>].golden).  This tool extracts the cksum
lines from a host.log and diffs them against a golden file:

  * a MISMATCH pinpoints an JIT instruction-correctness bug,
  * a MISSING tag means the form never ran (e.g. jit faulted / hung before it),
  * an EXTRA tag means the catalog grew without updating the golden.

Usage:
  tools/testcpu-diff.py [--golden FILE] LOG          # compare; exit 1 on any diff
  tools/testcpu-diff.py --update [--golden FILE] LOG  # rewrite golden from LOG
                                                       # (only after a verified HV run)
"""

import argparse
import importlib.util
import os
import re
import sys

# Match "<tag> cksum=<hex>" with or without the leading "[testcpu] " — jit
# diagnostic logging (jit-gap/yield) shares the host.log byte stream and can
# interleave a newline mid-line, splitting the "[testcpu] " prefix off the cksum
# line.  Anchoring on "<word> cksum=<hex>" recovers the tag either way.
LINE_RE = re.compile(r"(\w+)\s+cksum=([0-9a-fA-F]+)")
# jit logs "[jit-gap] <mnemonic> (...)" on every fallback to a VM step —
# a fallback means the VM (native) executed that instruction, so a matching
# checksum for that mnemonic is VM-assisted, not proof the JIT is right.
GAP_RE = re.compile(r"jit-gap\]\s+([a-z0-9_]+)")
BEGIN_RE = re.compile(r"\[testcpu\]\s+begin")
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_GOLDEN = os.path.join(ROOT, "tools", "tests", "cpu", "real", "golden", "testcpu.golden")
GEN_PY = os.path.join(ROOT, "tools", "gen-testcpu.py")


def parse_log(path):
    """Return ordered list of (tag, cksum) from a host.log."""
    out = []
    with open(path, "r", errors="replace") as f:
        for line in f:
            m = LINE_RE.search(line)
            if m:
                out.append((m.group(1), m.group(2).lower()))
    return out


def parse_fallbacks(path):
    """Count [jit-gap] fallbacks per mnemonic, but only within the test
    window (after '[testcpu] begin'), so BIOS/boot gaps don't count.  Returns
    {} for an HV log (no jit, no gaps)."""
    counts = {}
    in_window = False
    with open(path, "r", errors="replace") as f:
        for line in f:
            if BEGIN_RE.search(line):
                in_window = True
            if not in_window:
                continue
            m = GAP_RE.search(line)
            if m:
                counts[m.group(1)] = counts.get(m.group(1), 0) + 1
    return counts


def tag_to_mnemonic():
    """Map each catalog tag to its mnemonic (lowercased), via gen-testcpu.py.
    Returns {} if the catalog cannot be imported (annotation then skipped)."""
    try:
        spec = importlib.util.spec_from_file_location("gen_testcpu", GEN_PY)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
    except Exception:
        return {}
    out = {}
    for form in mod.CATALOG:
        if getattr(form, "mn", None):
            out[form.tag] = form.mn.lower()
            continue
        src = form.asm if form.asm is not None else (form.enc or "")
        words = src.strip().lower().split()
        while words and words[0] in ("rep", "repe", "repz", "repne", "repnz", "lock"):
            words.pop(0)   # the mnemonic is the string op, not the rep prefix
        if words:
            out[form.tag] = words[0]
    return out


def parse_golden(path):
    pairs = []
    with open(path, "r") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            tag, _, cksum = line.partition("=")
            pairs.append((tag.strip(), cksum.strip().lower()))
    return pairs


def write_golden(path, pairs, header_src=None):
    # preserve a leading comment header if the file already had one
    header = []
    if header_src and os.path.exists(header_src):
        with open(header_src) as f:
            for line in f:
                if line.startswith("#") or not line.strip():
                    header.append(line.rstrip("\n"))
                else:
                    break
    with open(path, "w") as f:
        if header:
            f.write("\n".join(header) + "\n")
        for tag, cksum in pairs:
            f.write(f"{tag}={cksum}\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log", help="session host.log to read cksum lines from")
    ap.add_argument("--golden", default=DEFAULT_GOLDEN,
                    help="golden file (default tools/tests/cpu/real/golden/testcpu.golden)")
    ap.add_argument("--update", action="store_true",
                    help="rewrite the golden from LOG (use only after a verified HV run)")
    args = ap.parse_args()

    got = parse_log(args.log)
    if not got:
        sys.exit(f"testcpu-diff: no '[testcpu] <tag> cksum=' lines in {args.log}")

    if args.update:
        write_golden(args.golden, got, header_src=args.golden)
        print(f"updated {args.golden} ({len(got)} forms)")
        return

    golden = parse_golden(args.golden)
    gmap = dict(golden)
    gotmap = dict(got)

    mismatches = [(t, gmap[t], gotmap[t])
                  for t, _ in golden if t in gotmap and gmap[t] != gotmap[t]]
    missing = [t for t, _ in golden if t not in gotmap]
    extra = [t for t, _ in got if t not in gmap]

    # Fallback attribution: a matching checksum whose mnemonic fell back to a
    # VM step was (at least partly) executed by the hypervisor, so the match does
    # NOT prove the JIT implements it.  Only meaningful for an jit run
    # (HV logs have no jit-gap lines).
    fallbacks = parse_fallbacks(args.log)
    t2m = tag_to_mnemonic()
    fb_forms = []
    if fallbacks and t2m:
        for t, _ in golden:
            if t in gotmap and gmap[t] == gotmap[t]:        # only matching forms
                mn = t2m.get(t)
                if mn and mn in fallbacks:
                    fb_forms.append((t, mn, fallbacks[mn]))

    for t, exp, act in mismatches:
        print(f"MISMATCH {t}: golden={exp} got={act}  (JIT BUG)")
    for t in missing:
        print(f"MISSING  {t}: never emitted (jit faulted/hung before it?)")
    for t in extra:
        print(f"EXTRA    {t}: in log but not golden (regenerate golden?)")
    for t, mn, n in fb_forms:
        print(f"FALLBACK {t}: matches, but mnemonic '{mn}' fell back to the VM "
              f"{n}x — PASS is VM-assisted, NOT jit-verified")

    ok = len(got)
    bad = len(mismatches) + len(missing)
    verified = ok - len(fb_forms) - len(mismatches)
    if bad == 0 and not extra:
        if fb_forms:
            print(f"\nMATCH but NOT FULLY VERIFIED: {len(golden) - len(fb_forms)} "
                  f"jit-native, {len(fb_forms)} VM-assisted (fell back).")
            print("  (an instruction is only verified when jit runs it itself — "
                  "zero fallback.)")
            sys.exit(2)
        print(f"OK: {ok}/{len(golden)} forms match golden, all jit-native")
        return
    print(f"\nFAIL: {len(mismatches)} mismatch, {len(missing)} missing, "
          f"{len(extra)} extra; {len(fb_forms)} VM-assisted "
          f"(of {len(golden)} golden forms)")
    sys.exit(1)


if __name__ == "__main__":
    main()
