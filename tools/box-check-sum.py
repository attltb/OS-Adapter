#!/usr/bin/env python3
"""box-check-sum.py <결과폴더> [<폴더2> …] — box-check.sh 의 표.  한 폴더: 엔진 셋과 «HYBRID ÷ 더 나은 엔진» · 여럿: HYBRID 끼리 나란히.
한 폴더에 대조군 QEMU 판 (<L>-<시나리오>-qwhpx · win-box-check.sh) 이 있으면 QEMU 열과 «HYBRID ÷ QEMU» 를 더한다 — 그 판은 끝까지
못 갔어도 (DONE 없음) 잰 데까지 싣는다 (QEMU 축의 한도 넘김도 결과다)."""
import glob, os, re, sys
R = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); sys.path.insert(0, R + '/tools/winbench/osab')
from osab_parse import parse_run
E = ('jit', 'hv', 'hybrid')

def dos(d):
    r = {}
    for p in glob.glob(d + '/*.TXT'):
        a = os.path.basename(p)[:-4].lower(); t = open(p, errors='replace').read()
        m = re.search(r'timed (\d+) gametics in (\d+) realtics', t); v = int(m[1]) * 35 / int(m[2]) if m else None
        if not m and a in ('pcpb', 'quake', 'quaked2'): m = re.search(r'([\d.]+) fps', t); v = float(m[1]) if m else None
        if v: r[a + ' fps'] = v
    return r

def win(d):
    r = {}
    for k, v in parse_run(d).items():
        if v is None: continue
        if k[0] == 'win': r[f'창 {k[1]} {"첫" if k[2] == "cold" else "데운"} ms'] = v
        elif k[0] == 'run' and k[1] not in ('7zb', 'q2', 'wb96', 'export'): r[f'{k[1]} ms'] = v
        elif k[0] == '7z': r['7-Zip MIPS'] = v
        elif k[0] == 'q2': r['Quake 2 fps'] = v
        elif k[0] == 'wb96': r[k[1]] = v
    return r

def load(d): return {} if not os.path.exists(d + '/DONE') else win(d) if os.path.exists(d + '/OUT.TXT') else dos(d)
def load_any(d): return {} if not os.path.isdir(d) else win(d) if os.path.exists(d + '/OUT.TXT') else dos(d)
def good(k, a, b): return (b / a if k.endswith(' ms') else a / b) if a and b else None      # a 가 b 의 몇 배로 좋은가
def f(x): return f'{x:11.1f}' if x else f'{"—":>11}'

fs = sys.argv[1:]
cells = sorted({tuple(os.path.basename(x).split('-')[:2]) for d in fs for x in glob.glob(d + '/*-*-*') if os.path.isdir(x)}, reverse=True)
for L, s in cells:
    if len(fs) == 1:
        v = {e: load(f'{fs[0]}/{L}-{s}-{e}') for e in E}
        qd = f'{fs[0]}/{L}-{s}-qwhpx'; qm = load_any(qd) if os.path.isdir(qd) else None
        qn = '' if qm is None or os.path.exists(qd + '/DONE') else ' (QEMU 판 끝까지 못 감)'
        print(f'\n{L + " " + s:20}' + ''.join(f'{x:>11}' for x in ('JIT', 'HV', 'HYBRID', '÷ max') + (('QEMU', '÷ QEMU') if qm is not None else ())) + qn)
        for k in dict.fromkeys(k for e in E for k in v[e]):
            j, h, y = (v[e].get(k) for e in E); q = [good(k, y, x) for x in (j, h) if x and y]
            line = f'{k:20}' + f(j) + f(h) + f(y) + (f'{min(q) * 100:10.0f}%' + (' ★' if min(q) < .8 else '  ') if q else f'{"":13}')
            if qm is not None:
                z = qm.get(k); g = good(k, y, z)
                line += f(z) + (f'{g * 100:10.0f}%' if g else '')
            print(line)
    else:
        v = [load(f'{d}/{L}-{s}-hybrid') for d in fs]
        if not any(v): continue
        print(f'\n{L + " " + s:20}' + ''.join(f'{os.path.basename(d.rstrip("/"))[-11:]:>11}' for d in fs) + '   (HYBRID · % = 첫 폴더 대비, 클수록 좋음)')
        for k in dict.fromkeys(k for x in v for k in x):
            print(f'{k:20}' + ''.join(f(x.get(k)) for x in v) + '  ' + ' · '.join(f'{good(k, x.get(k), v[0].get(k)) * 100:.0f}%' if x.get(k) and v[0].get(k) else '—' for x in v[1:]))
