#!/usr/bin/env python3
"""tools/v86cost-report.py <로그|출력 파일> [...] — V86COST.COM 결과를 ns/op 표로 (tools/tests/perf/v86cost.c).

입력은 `[v86] ...` 줄이 든 아무 파일 (VMM 로그 · 86Box 0xE9 로그 · DOS 에서 리디렉트한 파일).  파일마다 한 판.
  MHz      = tsc36 × 18.2065 / 36 / 10⁶  (BIOS 틱 36 개 동안의 TSC)
  ns/op    = 커널 TSC / ops / MHz × 1000
  net ns   = 커널 ns/op − 대조 커널 ns/op  (대조 = ctl=, 자기 자신이면 그대로)
여러 파일을 주면 열을 나란히 놓는다 (축 비교).
"""
import re
import sys

TICK_HZ = 1193182.0 / 65536.0


def parse(path):
    hdr, ks = {}, {}
    order = []
    with open(path, 'rb') as f:
        for raw in f:
            line = raw.decode('latin-1').strip()
            i = line.find('[v86]')
            if i < 0:
                continue
            line = line[i:]
            m = re.match(r'\[v86\] pe=(\d+) iopl=(\d+) tsc36=([0-9a-f]+)', line)
            if m:
                hdr = {'pe': int(m.group(1)), 'iopl': int(m.group(2)), 'tsc36': int(m.group(3), 16)}
                continue
            m = re.match(r'\[v86\] k=(\S+) ctl=(\S+) ops=(\d+) tsc=([0-9a-f]+)', line)
            if m:
                k = m.group(1)
                if k not in ks:
                    order.append(k)
                ks[k] = {'ctl': m.group(2), 'ops': int(m.group(3)), 'tsc': int(m.group(4), 16)}
    if not hdr:
        sys.exit(f'{path}: [v86] 머리 줄이 없다')
    mhz = hdr['tsc36'] * TICK_HZ / 36.0 / 1e6
    ns = {k: v['tsc'] / v['ops'] / mhz * 1000.0 for k, v in ks.items()}
    net = {k: ns[k] - (ns[v['ctl']] if v['ctl'] != k and v['ctl'] in ns else 0.0) for k, v in ks.items()}
    return {'hdr': hdr, 'mhz': mhz, 'ks': ks, 'ns': ns, 'net': net, 'order': order}


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    runs = [(p, parse(p)) for p in sys.argv[1:]]
    order = []
    for _, r in runs:
        for k in r['order']:
            if k not in order:
                order.append(k)
    for p, r in runs:
        h = r['hdr']
        print(f"# {p}: pe={h['pe']} iopl={h['iopl']} TSC {r['mhz']:.1f} MHz")
    head = f"{'커널':<10} {'대조':<10}" + ''.join(f" {'ns/op':>9} {'net ns':>9}" for _ in runs)
    print(head)
    for k in order:
        ctl = next((r['ks'][k]['ctl'] for _, r in runs if k in r['ks']), '')
        row = f"{k:<10} {ctl if ctl != k else '-':<10}"
        for _, r in runs:
            if k in r['ns']:
                row += f" {r['ns'][k]:9.1f} {r['net'][k]:9.1f}"
            else:
                row += f" {'':>9} {'':>9}"
        print(row)


if __name__ == '__main__':
    main()
