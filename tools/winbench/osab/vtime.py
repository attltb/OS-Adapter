#!/usr/bin/env python3
"""vtime.py <ours|qkvm> <출력.tsv> — 도는 판의 vCPU 스레드 시간을 10 ms 마다 나눠 적는다 (perf · 루트 없이 /proc 만).
  vtime.py --sum <출력.tsv> <OUT.TXT>   — 시나리오 시간표 (xp-copydel) 에 맞춰 단계마다: 벽시계 · 게스트 · 유저 · 커널 · 쉼 (ms) · 작은 폴트 · 문맥 교환 · 쓰기 호출 · 호스트의 더티 쪽 · 자는 자리 (wchan) 표본 수.
게스트 = KVM_RUN 안의 게스트 실행 (gtime) · 유저 = VMM/QEMU 코드 · 커널 = KVM 처리기 · 시스템콜 · 쉼 = HLT · 디스크 대기.  격리 코어 (nohz_full) 라야 시간이 정확하다."""
import os, re, subprocess, sys, time
HZ = os.sysconf("SC_CLK_TCK")
def stat(p):
    s = open(p + "/stat").read(); c = s[s.rfind(")") + 2:].split()
    return int(c[11]), int(c[12]), int(c[40]), int(c[7]) + int(c[9])      # utime stime gtime flt
def wait(T):
    s = open(T + "/stat").read(); st = s[s.rfind(")") + 2]
    try: w = open(T + "/wchan").read() or "0"
    except OSError: w = "?"
    return f"{st}:{w}"
def dirty():
    m = dict(re.findall(r"(Dirty|Writeback):\s+(\d+)", open("/proc/meminfo").read())); return f"{int(m['Dirty']) // 1024} {int(m['Writeback']) // 1024}"
def rec(ax, out):
    name = "kvm-vmm" if ax == "ours" else "qemu-system-i38"
    while True:
        r = subprocess.run(["pgrep", "-n", "-x", name], capture_output=True, text=True).stdout.split()
        if r: break
        time.sleep(0.2)
    pid = r[0]; time.sleep(8)
    best = max(os.listdir(f"/proc/{pid}/task"), key=lambda t: stat(f"/proc/{pid}/task/{t}")[2])   # 게스트 시간이 쌓이는 스레드 = vCPU
    T = f"/proc/{pid}/task/{best}"
    with open(out, "w") as f:
        f.write(f"# {ax} pid={pid} vcpu={best}\n")
        try:
            while True:
                u, s, g, flt = stat(T); pu, ps, pg, _ = stat(f"/proc/{pid}")
                io = dict(l.split(": ") for l in open(f"/proc/{pid}/io").read().splitlines())
                st = open(T + "/status").read(); cs = sum(map(int, re.findall(r"ctxt_switches:\s*(\d+)", st)))
                run = open(T + "/schedstat").read().split()[0]
                f.write(f"{time.monotonic():.4f} {run} {u} {s} {g} {flt} {cs} {io['syscw']} {io['syscr']} {pu + ps - u - s} {wait(T)} {dirty()}\n")
                time.sleep(0.01)
        except (OSError, ProcessLookupError, ValueError): pass
def summ(tsv, outtxt):
    L = [l.split() for l in open(tsv) if l[0] != "#"]; L = [l for l in L if len(l) == 13]
    R = [list(map(float, l[:10])) for l in L]; W = [l[10] for l in L]; D_ = [(int(l[11]), int(l[12])) for l in L]
    steps = [(m[1], float(m[2])) for m in re.finditer(r"\d+ ((?:copy|delete)\w+) time=([\d.]+)", open(outtxt, encoding="cp949", errors="replace").read())]
    # 단계의 시각 = t0 + 앞 단계들의 (걸린 시간 + 쉼 1.5 s + 단계마다 eps).  vCPU 가 단계 안에서 바쁘고 바로 앞 0.4 s 에 쉬는 t0 · eps 를 찾는다.
    import bisect
    T = [r[0] for r in R]
    at = lambda t: R[min(bisect.bisect_left(T, t), len(R) - 1)]
    def place(t0, eps):
        o, t = [], t0
        for _, d in steps: o.append((t, t + d / 1e3)); t += d / 1e3 + 1.5 + eps
        return o
    def score(t0, eps):
        v = 0
        for x, y in place(t0, eps):
            A, B, C, D = at(x - 0.4), at(x), at(min(x + 0.06, y)), at(y)
            v += (C[1] - B[1]) / 6e7 - (B[1] - A[1]) / 4e8 + 0.5 * (D[1] - B[1]) / 1e9 / (y - x)
        return v
    span = sum(d for _, d in steps) / 1e3 + 1.5 * len(steps)
    cand = [(score(t / 50, e / 250), t / 50, e / 250) for t in range(int(T[0] * 50), int((T[-1] - span) * 50)) for e in range(0, 16)]
    sc, t0, eps = max(cand); P = place(t0, eps)
    print(f"(맞춤 점수 {sc:.1f} / {1.5 * len(steps):.0f} · 단계 사이 덧시간 {eps * 1e3:.0f} ms)")
    print("단계      걸림 |  게스트   유저   커널    쉼 | 폴트  교환  쓰기  읽기  다른스레드ms   [ms]")
    for (n, d), (x, y) in zip(steps, P):
        A, B = at(x), at(y); k = 1000 / HZ; run = (B[1] - A[1]) / 1e6
        g = (B[4] - A[4]) * k; s_ = (B[3] - A[3]) * k; u = run - g - s_
        print(f"{n:9s} {d:5.0f} | {g:6.0f} {u:6.0f} {s_:6.0f} {d - run:6.0f} | {B[5]-A[5]:6.0f} {B[6]-A[6]:5.0f} {B[7]-A[7]:5.0f} {B[8]-A[8]:5.0f} {(B[9]-A[9])*k:6.0f}", end="  ")
        i, j = bisect.bisect_left(T, x), bisect.bisect_left(T, y); c = {}
        for w in W[i:j]: c[w] = c.get(w, 0) + 1
        dm = max((D_[q] for q in range(i, min(j + 1, len(D_)))), default=(0, 0))
        print(f"더티/쓰는중 {dm[0]}/{max((D_[q][1] for q in range(i, min(j + 1, len(D_)))), default=0)} MB  " + " ".join(f"{w}×{n}" for w, n in sorted(c.items(), key=lambda z: -z[1])[:5]))
summ(*sys.argv[2:4]) if sys.argv[1] == "--sum" else rec(*sys.argv[1:3])
