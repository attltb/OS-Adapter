#!/usr/bin/env python3
"""tools/index-check.py — tools/INDEX.md ↔ the files that are there, and prose naming a tool that is gone.

    tools/index-check.py            report; exit 1 if anything is found
    tools/index-check.py --warn     the same, one line per finding, always exit 0 (`make pivot`)

  1 every tracked file directly in tools/ and every folder there has exactly one entry
  2 every entry exists
  3 no tracked text says «tools/<name>.sh|.py» for a file that does not exist (third_party · the oracles' sources ·
    bench-results are not ours to fix; a line with (소실) (purged) (gone) is history, as in asset-check.sh)
"""
import os, re, subprocess, sys

os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
if not os.path.exists(".git"):                      # a source archive: nothing to compare with
    sys.exit(0)
git = lambda *a: subprocess.run(["git", *a], capture_output=True, text=True, errors="replace").stdout.splitlines()

have = set()
for f in git("ls-files", "--cached", "--others", "--exclude-standard", "tools"):
    if os.path.lexists(f) and not os.path.islink(f):
        p = f.split("/")
        have.add(p[1] if len(p) == 2 else p[1] + "/")
listed = re.findall(r"^- `([^`]+)` — ", open("tools/INDEX.md", encoding="utf-8").read(), re.M)

bad = [f"INDEX.md has no line for tools/{n}" for n in sorted(have - set(listed))]
bad += [f"INDEX.md lists tools/{n}, which is not there" for n in sorted(set(listed) - have)]
bad += [f"INDEX.md lists tools/{n} more than once" for n in sorted({n for n in listed if listed.count(n) > 1})]

for l in git("grep", "-nIE", r"(^|[^A-Za-z0-9_./-])tools/[A-Za-z0-9_.-]+\.(sh|py)", "--", ".", ":!third_party", ":!bench-results",
             ":!tools/86box", ":!tools/bochs", ":!tools/disks"):
    f, n, text = l.split(":", 2)
    if re.search(r"\((소실|purged|gone)\)", text):
        continue
    for t in re.findall(r"(?<![A-Za-z0-9_./-])tools/[A-Za-z0-9_.-]+\.(?:sh|py)\b", text):
        if not os.path.exists(t):
            bad.append(f"{f}:{n} names {t}, which is not there")

warn = "--warn" in sys.argv
for b in bad:
    print(("  [tools-check] ★ " if warn else "  ") + b)
if not warn:
    print(f"[tools-check] {len(bad)} finding(s)" if bad else f"[tools-check] clean — {len(listed)} entries")
sys.exit(1 if bad and not warn else 0)
