#!/usr/bin/env python3
"""tools/perfcase-hotlines.py — perf record 표본을 vCPU 스레드 · 64 B 줄 단위로 모아 두 판을 비교한다

    tools/perfcase-hotlines.py <빠른 판.data> <느린 판.data> [상위 N]

흔들림 조사(docs/cpu/DESIGN-PERF-CASES.md §7): 같은 일을 하는데 IPC 가 떨어진 판에서 «어느 호스트 코드 줄» 이 표본을
더 먹는지.  번역된 코드는 판마다 주소가 다르므로 줄 주소 그대로가 아니라 «그 판 안의 몫» 을 순위로 늘어놓는다.
C 심볼(kvm-vmm)은 심볼 이름으로 모은다.
"""
import collections, subprocess, sys


def lines(path):
    out = subprocess.run(["perf", "script", "-i", path, "-F", "tid,ip,sym,dso"], capture_output=True, text=True).stdout
    per_tid = collections.Counter(l.split()[0] for l in out.splitlines() if l.strip())
    tid = None
    for t, _ in per_tid.most_common():
        if any(("[JIT]" in l or "perf-" in l) for l in out.splitlines() if l.split() and l.split()[0] == t):
            tid = t; break
    tid = tid or per_tid.most_common(1)[0][0]
    c = collections.Counter(); n = 0
    for l in out.splitlines():
        p = l.split()
        if len(p) < 2 or p[0] != tid: continue
        n += 1
        ip = int(p[1], 16)
        rest = " ".join(p[2:])
        if "kvm-vmm" in rest and "[unknown]" not in rest:
            c["C " + p[2]] += 1
        elif "libc" in rest or "vdso" in rest or "kernel" in rest:
            c["lib " + (p[2] if len(p) > 2 else "?")] += 1
        else:
            c[f"JIT {ip >> 6 << 6:#x}"] += 1
    return c, n, tid


def main():
    a, b = sys.argv[1], sys.argv[2]
    top = int(sys.argv[3]) if len(sys.argv) > 3 else 25
    ca, na, ta = lines(a); cb, nb, tb = lines(b)
    print(f"빠른 판 {a}: vCPU tid {ta} · 표본 {na}\n느린 판 {b}: vCPU tid {tb} · 표본 {nb}\n")
    for nm, c, n in (("빠른", ca, na), ("느린", cb, nb)):
        jit = sum(v for k, v in c.items() if k.startswith("JIT"))
        cc = sum(v for k, v in c.items() if k.startswith("C "))
        print(f"{nm}: 번역 코드 {jit / n * 100:.1f} % · C {cc / n * 100:.1f} % · 기타 {(n - jit - cc) / n * 100:.1f} %"
              f" · 서로 다른 JIT 줄 {sum(1 for k in c if k.startswith('JIT'))}")
    print("\n| 순위 | 빠른 판 줄 | 몫 % | 느린 판 줄 | 몫 % |\n|---|---|---|---|---|")
    fa = ca.most_common(top); fb = cb.most_common(top)
    for i in range(top):
        x = fa[i] if i < len(fa) else ("", 0); y = fb[i] if i < len(fb) else ("", 0)
        print(f"| {i + 1} | {x[0]} | {x[1] / na * 100:.2f} | {y[0]} | {y[1] / nb * 100:.2f} |")


if __name__ == "__main__":
    main()
