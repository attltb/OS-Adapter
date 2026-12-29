#!/usr/bin/env python3
"""osab-probe-sum.py <판 폴더…> — osab-probe 결과에서 바쁜 구간 (vCPU 가 쉬지 않은 연속 표본) 을 잘라 구간마다
게스트 IPC · 게스트 사이클 몫 · exit 이유별 초당 수를 낸다.  구간 = 시나리오의 sleep 5 s 로 갈린 덩어리 (xp-h1: 복사 · 압축 · 7-Zip b)."""
import json, re, sys
def load(d):
    rows = []
    for l in open(d + "/probe.tsv"):
        if l.startswith("#"): continue
        f = dict(x.split("=", 1) for x in l.rstrip("\n").split("\t"))
        r = {"t": float(f["t"]), "vcpu": float(f["vcpu"]), "others": float(f["others"]), "top": f["top"]}
        if "kstat" in f: r["k"] = json.loads(f["kstat"])
        rows.append(r)
    # 우리 축: VMM 로그의 [kstat] (같은 CLOCK_MONOTONIC) — 표본 시각에 가장 가까운 앞 줄
    try:
        ks = []
        for l in open(d + "/vmm.log", errors="replace"):
            if l.startswith("[kstat] t="):
                m = dict(x.split("=", 1) for x in l.split()[1:] if "=" in x)
                try: t = float(m.pop("t"))
                except (KeyError, ValueError): continue
                ks.append((t, {k: int(v) for k, v in m.items() if v.isdigit()}))   # 다른 스레드 줄이 끼면 그 값만 버린다
        for r in rows:
            prev = [k for t, k in ks if t <= r["t"]]
            if prev: r["k"] = prev[-1]
    except FileNotFoundError: pass
    perf = []
    cur = {}
    for l in open(d + "/probe.tsv.perf"):
        p = l.strip().split(",")
        if len(p) < 4 or not re.match(r"[\d.]+$", p[0]): continue
        try: cur.setdefault(float(p[0]), {})[p[3]] = int(p[1])
        except ValueError: pass
    t0 = rows[0]["t"] - (rows[1]["t"] - rows[0]["t"]) if len(rows) > 1 else 0
    for ts in sorted(cur): perf.append((t0 + ts, cur[ts]))
    return rows, perf
def segments(rows, thr=1.5):
    seg, out = [], []
    for r in rows:
        if r["vcpu"] >= thr * (rows[1]["t"] - rows[0]["t"]) / 2: seg.append(r)
        elif seg: out.append(seg); seg = []
    if seg: out.append(seg)
    return [s for s in out if len(s) >= 3]
KEYS = ["exits", "io_exits", "mmio_exits", "irq_window_exits", "halt_exits", "irq_exits", "signal_exits", "request_irq_exits",
        "pf_taken", "pf_fixed", "tlb_flush", "invlpg", "insn_emulation", "irq_injections", "hypercalls"]
for d in sys.argv[1:]:
    rows, perf = load(d)
    print(f"== {d}")
    for i, s in enumerate(segments(rows)):
        a, b = s[0]["t"] - (s[1]["t"] - s[0]["t"]), s[-1]["t"]
        # 첫 · 마지막 표본은 경계가 섞이니 뺀 안쪽
        inner = s[1:-1] if len(s) > 4 else s
        ia, ib = inner[0]["t"] - (s[1]["t"] - s[0]["t"]), inner[-1]["t"]
        dur = ib - ia
        g = {k: 0 for k in ("cycles:G", "instructions:G", "cycles:H", "instructions:H")}
        for t, v in perf:
            if ia < t <= ib + 0.5:
                for k in g: g[k] += v.get(k, 0)
        kb = [r for r in rows if r["t"] <= ia and "k" in r]; ke = [r for r in rows if r["t"] <= ib and "k" in r]
        ex = {}
        if kb and ke:
            for k in KEYS:
                if k in ke[-1]["k"]: ex[k] = (ke[-1]["k"][k] - kb[-1]["k"].get(k, 0)) / dur
        cpu = sum(r["vcpu"] for r in inner) / dur; oth = sum(r["others"] for r in inner) / dur
        ipc = g["instructions:G"] / g["cycles:G"] if g["cycles:G"] else 0
        gs = g["cycles:G"] / (g["cycles:G"] + g["cycles:H"]) if g["cycles:G"] else 0
        print(f"  구간{i} {len(s)*2:3.0f}s  vCPU {cpu:.2f} · 다른 스레드 {oth:.2f} 코어 · 게스트 IPC {ipc:.3f} · 게스트 사이클 몫 {gs*100:.1f} % · 게스트 Ginsn/s {g['instructions:G']/dur/1e9:.2f}")
        print("        /s: " + " ".join(f"{k}={v:.0f}" for k, v in ex.items() if v >= 0.5))
