#!/usr/bin/env python3
"""tools/gtime-audit.py — guest device code must read guest-visible time through guest_now() (src/tools/gtime.h).

Lists every tsc_now() / tsc_rdtsc() call under src/guest by enclosing function and fails on any that is not in
tools/gtime-allow.txt (instrumentation, logs, host-side work — they measure the host, not the guest).  A device
that reads tsc_now() for state the guest can observe is a second copy of G (DESIGN-PACER §9 I1): when option 2
moves G's source to the executed cycles, that copy silently keeps running on the host clock.

  tools/gtime-audit.py          # 0 = clean, 1 = unlisted direct reads (printed)
  tools/gtime-audit.py --list   # every direct read with its function
"""
import re, sys, glob, os
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FN = re.compile(r'^[A-Za-z_][\w\s\*]*?\b([A-Za-z_]\w*)\s*\([^;]*$')
def scan():
    out = []
    for f in sorted(glob.glob(os.path.join(ROOT, 'src/guest/**/*.c'), recursive=True)):
        fn = '(file)'
        for i, l in enumerate(open(f, errors='replace')):
            if l[:1].isalpha() and '(' in l and not l.rstrip().endswith(';'):
                m = FN.match(l)
                if m: fn = m.group(1)
            code = re.sub(r'/\*.*?\*/', '', l).split('//')[0]
            st = l.strip()
            if st.startswith(('*', '/*')): continue
            for k in ('tsc_now()', 'tsc_rdtsc()'):
                if k in code:
                    out.append((os.path.relpath(f, ROOT), fn, k, i + 1))
    return out
def allow():
    a = set()
    for l in open(os.path.join(ROOT, 'tools/gtime-allow.txt')):
        l = l.split('#')[0].split()
        if len(l) >= 2: a.add((l[0], l[1]))
    return a
hits = scan()
if '--list' in sys.argv:
    for f, fn, k, ln in hits: print(f'{f}:{ln} {fn} {k}')
    sys.exit(0)
ok = allow()
bad = [h for h in hits if (h[0], h[1]) not in ok]
for f, fn, k, ln in bad: print(f'gtime-audit: {f}:{ln} {fn}() reads {k} directly — guest-visible time goes through guest_now()')
print(f'gtime-audit: {len(hits)} direct reads, {len(hits) - len(bad)} allowed, {len(bad)} unlisted')
sys.exit(1 if bad else 0)
