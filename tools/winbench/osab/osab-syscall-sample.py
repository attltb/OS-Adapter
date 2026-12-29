#!/usr/bin/env python3
"""osab-syscall-sample.py <out.tsv> [ms] — vCPU 스레드 (kvm-vmm 의 주 스레드) 의 스케줄 상태를 ms 마다 찍는다 (/proc/<pid>/task/<tid>/stat
셋째 칸: R 실행 (KVM_RUN 안 포함) · S 잠듦 (HLT 파크 ppoll) · D 디스크 대기 — D 는 «D/<wchan>» 으로 무엇을 기다리는지).  100 ms 마다 한 줄: t · 상태별 표본 수.
(/proc/…/syscall 은 ptrace_scope=1 이면 못 읽는다.)  대조 벤치 H3 · BENCH-COMPARISON §8.5."""
import os, subprocess, sys, time, collections
out = sys.argv[1]; per = float(sys.argv[2]) / 1000 if len(sys.argv) > 2 else 0.001
while True:
    p = subprocess.run(["pgrep", "-n", "-x", "kvm-vmm"], capture_output=True, text=True).stdout.strip()
    if p: break
    time.sleep(0.2)
path = f"/proc/{p}/task/{p}/stat"
with open(out, "w") as f:
    f.write(f"# pid={p} per={per}\n")
    c = collections.Counter(); t0 = time.monotonic()
    while True:
        try:
            with open(path) as s: k = s.read().rsplit(")", 1)[1].split()[0]
        except OSError: break
        if k == "D":                                    # what it waits on (wchan — same uid, no ptrace needed)
            try:
                with open(f"/proc/{p}/task/{p}/wchan") as w: k = "D/" + (w.read().strip() or "?")
            except OSError: pass
        c[k] += 1
        now = time.monotonic()
        if now - t0 >= 0.1:
            f.write(f"{now:.3f}\t" + " ".join(f"{a}:{b}" for a, b in c.most_common()) + "\n"); f.flush()
            c.clear(); t0 = now
        time.sleep(per)
