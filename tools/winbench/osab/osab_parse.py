"""osab_parse.py — osab 판 폴더 하나 (OUT.TXT · CPU.CSV · 7ZB.TXT · qconsole.log · clock.txt) 를 읽는다.
osab-sum.py (표) 와 tools/bench-share.py (공유 기록) 가 같이 쓴다."""
import csv, os, re, statistics


def parse_run(d):
    r = {}
    try:
        lines = open(os.path.join(d, "OUT.TXT"), encoding="cp949", errors="replace").read().splitlines()
    except OSError:
        return None
    rnd = None
    for ln in lines:
        m = re.match(r"\d+ log (\w+)", ln)
        if m:
            rnd = m.group(1)
            continue
        m = re.match(r"\d+ (\w+) win=([-\d.]+) idle=([-\d.]+)(?: list=([-\d.]+) items=(\d+))?", ln)
        if m and rnd and rnd.startswith("round"):
            name = m.group(1)
            v = float(m.group(4)) if m.group(4) else float(m.group(2))   # 폴더는 목록이 찰 때까지
            if v >= 0:
                r.setdefault(("win", name, "cold" if rnd == "round1" else "warm"), []).append(v)
            continue
        m = re.match(r"\d+ (\w+) time=([-\d.]+) rc=(-?\d+)", ln)
        if m:
            r[("run", m.group(1))] = float(m.group(2)) if m.group(3) == "0" else None
            continue
        m = re.match(r"marker (\w+) shown=([\d.]+)", ln)
        if m:
            r[("mk", m.group(1))] = float(m.group(2))
        m = re.match(r"osab start qpf=\d+ tick=(\d+)", ln)
        if m:
            r[("tick",)] = int(m.group(1))
    if ("mk", "ff00ff") in r and ("mk", "00ffff") in r:
        r[("span",)] = (r[("mk", "00ffff")] - r[("mk", "ff00ff")]) / 1000.0
    for k in [k for k in r if k[0] == "win"]:
        r[k] = statistics.median(r[k])
    # 7-Zip 벤치 Tot 줄: 사용률 · R/U MIPS · 평점 MIPS
    try:
        for ln in open(os.path.join(d, "7ZB.TXT"), errors="replace"):
            m = re.match(r"Tot:\s+(\d+)\s+(\d+)\s+(\d+)", ln)
            if m:
                r[("7z",)] = int(m.group(3))
    except OSError:
        pass
    try:
        for ln in open(os.path.join(d, "qconsole.log"), errors="replace"):
            m = re.search(r"(\d+) frames, ([\d.]+) seconds: ([\d.]+) fps", ln)
            if m:
                r[("q2",)] = float(m.group(3))
    except OSError:
        pass
    # WinBench 96 내보내기 (w95 · 12-14): «CPUmark16   5440  Unknown» 줄
    try:
        for ln in open(os.path.join(d, "PROC.TXT"), errors="replace"):
            m = re.match(r"(CPUmark(?:16|32))\s+(\d+)\s", ln)
            if m:
                r[("wb96", m.group(1))] = int(m.group(2))
    except OSError:
        pass
    # 바쁜 시간: 1 초 표본 합 (게스트 시계)
    try:
        rows = list(csv.reader(open(os.path.join(d, "CPU.CSV"), errors="replace")))[1:]
        vals = []
        for row in rows:
            try:
                vals.append(float(row[1]))
            except (ValueError, IndexError):
                pass
        # 첫 표본은 typeperf 의 시작값 (쓰레기) — 버린다
        r[("busy",)] = sum(vals[1:]) / 100.0
        r[("busyn",)] = len(vals) - 1
    except OSError:
        pass
    try:
        c = open(os.path.join(d, "clock.txt")).read()
        m = re.search(r"ratio\(host/guest\)=([\d.]+)", c)
        r[("ratio",)] = float(m.group(1)) if m else None
        m = re.search(r"boot_to_osab_host=([\d.]+)s", c)
        r[("boot",)] = float(m.group(1)) if m else None
        r[("verdict",)] = re.search(r"verdict=(\S+)", c).group(1)
    except (OSError, AttributeError):
        pass
    return r
