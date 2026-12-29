#!/usr/bin/env python3
"""Reassemble a scenario report out of our axis's run log.

The guest prints its report through the 0xE9 console, and the host writes its
own device log to the same stream.  The two interleave INSIDE a line: the unit
tester logs `[ut] snapshot 640x400` in the middle of the scenario line, and the
rest of that line — the dims and the screen CRC — continues on the next physical
line with no tag on it.

A naive `grep '^\\[SRFEAT\\]'` therefore returns the scenario names and silently
drops every `crc=`, which is what build/verify/*.ours.txt looked like: a report
with the answer column missing.  Reassembly is the fix, not a wider grep — the
tail lines carry no tag to match on.

Rules, in the order they are applied to each physical line:
  * strip `[ut] …` to end of line   (host fragment spliced into ours)
  * a line starting with a scenario tag begins a new record
  * a line starting with whitespace continues the current record
  * anything else is host logging and is dropped

    tools/vga-report.py /tmp/osa-run/default/log > build/verify/x.ours.txt
    tools/vga-report.py log --tags SRFEAT,APPSCEN,VGATRANS
"""

import argparse
import re
import sys

DEFAULT_TAGS = "SRFEAT,APPSCEN,VGATRANS,CLHICOL,SCRNCRC"


def reassemble(lines, tags):
    tag_re = re.compile(r"^\[(" + "|".join(re.escape(t) for t in tags) + r")\]")
    ut_re = re.compile(r"\[ut\].*$")

    out, cur = [], None
    for raw in lines:
        line = ut_re.sub("", raw.rstrip("\n").rstrip("\r"))
        if tag_re.match(line):
            if cur is not None:
                out.append(cur)
            cur = line
        elif cur is not None and line[:1] in (" ", "\t"):
            cur += line.rstrip()
        elif line.startswith("["):
            # A host log line ends the record; the guest's own continuations
            # always start with whitespace.
            if cur is not None:
                out.append(cur)
            cur = None
    if cur is not None:
        out.append(cur)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log", help="run log (e.g. /tmp/osa-run/default/log)")
    ap.add_argument("--tags", default=DEFAULT_TAGS,
                    help="comma-separated report tags (default: %(default)s)")
    args = ap.parse_args()

    with open(args.log, "r", errors="replace") as f:
        lines = f.readlines()

    for rec in reassemble(lines, [t for t in args.tags.split(",") if t]):
        print(rec)
    return 0


if __name__ == "__main__":
    sys.exit(main())
