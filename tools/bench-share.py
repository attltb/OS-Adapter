#!/usr/bin/env python3
"""bench-share.py — 벤치 결과를 PC · OS 사이에서 나눠 보는 작은 기록 (docs/bench/runs/*.json · 커밋한다).  규약 = docs/bench/README.md.

  stamp   <결과 폴더>                     캠페인 시작 때의 조건을 <폴더>/share-cond.json 에 (하니스가 부른다)
  record  <결과 폴더> [옵션]              osab 캠페인 · bench-suite 결과 폴더 → 기록 파일 하나 (하니스가 끝에 부른다)
            --name 이름 · --note 글 · --cond 키=값 (여러 번) · --env <env.txt> (조건을 다른 갈래의 env.txt 에서)
            --here (옛 결과: 호스트 칸을 지금 이 PC 에서 채움 — 같은 PC 일 때만) · --no-clock-ok (시계 비율 없는 판도 넣음)
  add     --name 이름 --axis 축 항목=v1,v2,… …    하니스 없이 손으로 잰 값 (같은 --name --date 로 다시 부르면 축이 더해진다)
            --date YYYYmmdd-HHMM · --note · --cond
  list    [글자…]                         기록 목록 (글자 = 파일 이름에 모두 들어 있어야)
  compare <기록[:축]> <기록[:축]> …       첫 칸을 기준으로 나란히 · 다른 조건을 먼저 적는다.  기록 = 파일 이름의 일부
            --ratio <축>   값 대신 «같은 기록 안의 그 축» 에 대한 비율 (다른 PC 끼리 볼 때) · --only 글자 (항목 거르기)
"""
import argparse, datetime, glob, hashlib, json, os, platform, re, statistics as st, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RUNS = os.path.join(ROOT, "docs", "bench", "runs")
sys.path[:0] = [os.path.join(ROOT, "tools"), os.path.join(ROOT, "tools", "winbench", "osab")]
for f in (sys.stdout, sys.stderr):
    f.reconfigure(encoding="utf-8")      # 윈도우 콘솔 기본은 cp949


def rd(p):
    try: return open(p, encoding="utf-8", errors="replace").read()
    except OSError: return ""

def git(*a):
    p = subprocess.run(["git", "-C", ROOT, *a], capture_output=True, text=True, encoding="utf-8", errors="replace")
    return p.stdout.strip()

# ── 조건 ────────────────────────────────────────────────────────────────────────────────────────────────────────────
def host_id(cpu, osname):
    s = re.sub(r"\(R\)|\(TM\)|\bCPU\b|@.*| with .*|\d+-Core.*|Processor", " ", cpu, flags=re.I)
    return "-".join(re.findall(r"[a-z0-9]+", s.lower())) + "-" + osname.lower()

def host_now():
    """PC 이름 · 사용자 이름은 넣지 않는다 — PC 는 CPU 모델 + OS 로 가른다."""
    h = {"os": platform.system(), "kernel": platform.release(), "cores": os.cpu_count()}
    if h["os"] == "Windows":
        import ctypes, winreg
        h["kernel"] = platform.version()
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as k:
            h["cpu"] = winreg.QueryValueEx(k, "ProcessorNameString")[0].strip()
        class MS(ctypes.Structure):      # the total the OS sees (as Linux MemTotal) — not the installed size (iGPU memory comes off)
            _fields_ = [("len", ctypes.c_ulong), ("load", ctypes.c_ulong), ("phys", ctypes.c_ulonglong), ("availp", ctypes.c_ulonglong),
                        ("page", ctypes.c_ulonglong), ("availpg", ctypes.c_ulonglong), ("virt", ctypes.c_ulonglong),
                        ("availv", ctypes.c_ulonglong), ("availx", ctypes.c_ulonglong)]
        ms = MS(); ms.len = ctypes.sizeof(MS)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(ms)): h["ram_gb"] = round(ms.phys / 1073741824, 1)
    else:
        m = re.search(r"model name\s*:\s*(.+)", rd("/proc/cpuinfo")); h["cpu"] = m.group(1).strip() if m else platform.machine()
        m = re.search(r"MemTotal:\s*(\d+)", rd("/proc/meminfo")); h["ram_gb"] = round(int(m.group(1)) / 1048576, 1) if m else None
        iso = rd("/sys/devices/system/cpu/isolated").strip() or rd("/sys/devices/system/cpu/nohz_full").strip()
        h["isolated"] = "" if iso == "(null)" else iso
        n = re.split(r"[,-]", h["isolated"])[0] if h["isolated"] else "0"
        h["governor"] = rd(f"/sys/devices/system/cpu/cpu{n}/cpufreq/scaling_governor").strip()
        h["thp"] = (re.search(r"\[(\w+)\]", rd("/sys/kernel/mm/transparent_hugepage/enabled")) or [None, ""])[1]
    h["id"] = host_id(h["cpu"], h["os"])
    return h

def knobs_now():
    """켜 둔 우리 노브 — 환경 변수 가운데 src 가 이름으로 읽는 것 · 벤치 하니스의 것."""
    names = set(re.findall(r'"([A-Z][A-Z0-9_]{2,})"', git("grep", "-hE", r'(getenv|knob|env)[a-z_]* *\( *"[A-Z]', "--", "src")))
    skip = {"BENCH_ALERT", "BENCH_INI", "BENCH_SHARE", "BENCH_RETRY", "BENCH_BASELINE", "OSAB_BASELINE",   # 값에 안 걸리는 하니스 설정 · ini 는 따로 적힌다
            "HOME", "PATH", "USER", "LOGNAME", "DISPLAY", "WAYLAND_DISPLAY", "LANG", "TERM", "SHELL", "TMPDIR", "PWD", "HOSTNAME"}
    out = {}
    for k, v in os.environ.items():
        if (k in names or re.match(r"(OSAB|BENCH)_", k)) and k not in skip and not k.startswith(("XDG_", "LC_")):
            out[k] = v.replace(os.path.expanduser("~"), "~")
    return out

def tools_now():
    """재는 바이너리 — 우리 VMM 의 해시 · QEMU 판.  osab-campaign 은 env.txt 에도 적는다 (그쪽이 이긴다)."""
    c = {}; v = os.environ.get("OSA_VMM") or os.path.join(ROOT, "build", "kvm-vmm")
    if os.path.exists(v): c["vmm_sha"] = hashlib.sha256(open(v, "rb").read()).hexdigest()[:16]
    try: q = subprocess.run(["bash", os.path.join(ROOT, "tools/osa-tool.sh"), "--version", "qemu"], capture_output=True, text=True).stdout
    except OSError: q = ""
    m = re.search(r"version (\S+)", q)
    if m: c["qemu"] = m[1]
    return c

def stamp(a):
    p = os.path.join(a.dir, "share-cond.json")
    if os.path.exists(p): return              # 이어 돌리기 — 첫 조건을 지킨다
    json.dump({"host": host_now(), "knobs": knobs_now(), "tools": tools_now()}, open(p, "w", encoding="utf-8"), ensure_ascii=False, indent=1)

def parse_env(t):
    """osab-campaign 의 env.txt · bench-suite 의 meta.txt"""
    c, h = {}, {}
    def g(rx, n=1):
        m = re.findall(rx, t, re.M); return (m[-1] if isinstance(m[-1], str) else m[-1][n - 1]).strip() if m else None
    m = re.search(r"^# (?:캠페인|bench-suite) (\d{4})-(\d\d)-(\d\d)[T ](\d\d):(\d\d)", t, re.M)
    if m: c["date"] = "".join(m.groups()[:3]) + "-" + "".join(m.groups()[3:])
    c["os"] = g(r"· os=(\S+)"); c["commit"] = g(r"^kvm-vmm: ([0-9a-f]{7,})") or g(r"^HEAD ([0-9a-f]{7,})")
    c["dirty"] = bool(re.search(r"^kvm-vmm: \S+ [1-9]\d* 바뀐|\(\+src 변경\)", t, re.M))
    c["vmm_sha"] = g(r"kvm-vmm ([0-9a-f]{16})$"); c["qemu"] = g(r"^qemu: .*version (\S+)"); c["master"] = g(r"^master: ([0-9a-f]+)")
    c["dosbox_x"] = g(r"^dosbox-x: (.+)"); c["ini"] = g(r"^ini: (\S+)")
    m = re.search(r"^host: (\S+) · +(.+?) · governor (.*)", t, re.M)
    if m:
        h = {"os": "Linux", "kernel": m[1], "cpu": m[2].strip(), "governor": re.sub(r"코어 \d+ ", "", m[3]).strip()}
        h["id"] = host_id(h["cpu"], "Linux")
        m = re.search(r"isolcpus=(?:[a-z_]+,)*([\d,-]+)", t); h["isolated"] = m[1] if m else ""
    return {k: v for k, v in c.items() if v}, h

# ── 값 ──────────────────────────────────────────────────────────────────────────────────────────────────────────────
FIX = {("span",): "시나리오 길이 s", ("busy",): "바쁜 시간 s", ("boot",): "부팅→첫 표식 s", ("7z",): "7-Zip b 평점 MIPS ↑", ("q2",): "Quake 2 fps ↑"}
RUNLAB = {"copy": "복사", "zip": "7-Zip 압축", "unzip": "7-Zip 풀기", "delete": "지우기", "7zb": "7-Zip b 전체", "q2": "Quake 2 단계"}

def item(k):
    if k in FIX: return FIX[k]
    if k[0] == "win": return f"창 {k[1]} {'첫' if k[2] == 'cold' else '데운'} ms"
    if k[0] == "run": return f"{RUNLAB.get(k[1], k[1])} ms"
    if k[0] == "wb96": return f"WinBench 96 {k[1]} ↑"

def axis_dirs(d):
    return [x for x in sorted(os.listdir(d)) if os.path.isdir(os.path.join(d, x)) and not x.startswith("_")]

def read_win(d, noclock):
    from osab_parse import parse_run
    out = {}
    for ax in axis_dirs(d):
        vals, names, drop = {}, [], []
        for rn in sorted(glob.glob(os.path.join(d, ax, "r*"))):
            r = parse_run(rn)
            if not r: continue
            q = r.get(("ratio",)); b = os.path.basename(rn)
            if (q is None and not noclock) or (q is not None and not 0.97 <= q <= 1.03):
                drop.append(f"{b}: 시계 비율 {q}"); continue
            names.append(b)
            for k, v in r.items():
                if isinstance(k, tuple) and v is not None and item(k): vals.setdefault(item(k), {})[b] = round(v, 2)
            if q is not None: vals.setdefault("시계 호스트/게스트", {})[b] = round(q, 4)
        if names or drop: out[ax] = pack(vals, names, drop)
    return out

def read_dos(d):
    from bench_score import score, SCREEN_ONLY
    unit = {"dhry": "Dhrystones/s", "whet": "MIPS"}
    out = {}
    for ax in axis_dirs(d):
        vals, names, drop = {}, set(), []
        for f in sorted(glob.glob(os.path.join(d, ax, "*.out"))):
            m = re.match(r"(.+)\.(\d+)\.out$", os.path.basename(f))
            if not m: continue
            app, n = m[1], "r" + m[2]; t = rd(f); v = re.search(r"── 판정: (\S+)", t); q = re.search(r"ratio=([\d.]+)", t)
            if not v or v[1] != "OK": drop.append(f"{app} {n}: 판정 {v[1] if v else '없음'}"); continue
            if q and not 0.97 <= float(q[1]) <= 1.03: drop.append(f"{app} {n}: 시계 비율 {q[1]}"); continue
            s = score(app, t, f)
            if s is None:
                if app not in SCREEN_ONLY: drop.append(f"{app} {n}: 점수 못 읽음")
                continue
            names.add(n); vals.setdefault(f"{app} {unit.get(app.rstrip('LX'), 'fps')} ↑", {})[n] = s
        if names or drop: out[ax] = pack(vals, sorted(names), drop)
    return out

def pack(vals, names, drop):
    """값 = 판 순서의 배열 (names 와 같은 자리 · 없는 판은 null)"""
    r = {"runs": names}
    if drop: r["dropped"] = drop
    r["values"] = {k: [v.get(n) for n in names] for k, v in vals.items()}
    return r

def save(rec):
    os.makedirs(RUNS, exist_ok=True)
    p = os.path.join(RUNS, f"{rec['date']}-{rec['host']['id']}-{rec['name']}.json")
    s = json.dumps(rec, ensure_ascii=False, indent=1)
    s = re.sub(r"\[\s+([^\[\]{}]*?)\s+\]", lambda m: "[" + re.sub(r"\s*\n\s*", " ", m[1]) + "]", s)   # 항목 하나 = 한 줄
    with open(p, "w", encoding="utf-8", newline="\n") as f: f.write(s + "\n")
    print(f"[bench-share] {os.path.relpath(p, ROOT)} — 축 {' · '.join(rec['axes'])}  (커밋해야 다른 PC 가 본다)")

def conds(a): return dict(x.split("=", 1) for x in a.cond or [])

def record(a):
    d = a.dir.rstrip("/\\")
    own = rd(os.path.join(d, "env.txt")) or rd(os.path.join(d, "meta.txt"))
    c, h = parse_env(own)
    sc = json.loads(rd(os.path.join(d, "share-cond.json")) or "{}")
    if a.env: c2, h2 = parse_env(rd(a.env)); h = h or h2; c.setdefault("qemu", c2.get("qemu"))
    if a.here and not sc:                     # 그때 적힌 것이 이기고, 지금 채운 칸은 이름을 남긴다
        now = host_now(); late = [k for k in now if k not in h]
        h = {**now, **h, "filled_later": " ".join(late)}
    h = sc.get("host") or h
    if not h.get("id"): sys.exit("[bench-share] 호스트를 모른다 — 이 PC 에서 잰 것이면 --here, 아니면 --env <같은 PC 의 env.txt>")
    win = bool(glob.glob(os.path.join(d, "*", "r*", "OUT.TXT")))
    axes = read_win(d, a.no_clock_ok) if win else read_dos(d)
    if not axes: sys.exit(f"[bench-share] {d}: 읽을 판이 없다")
    if "vmm_sha" not in c and os.path.exists(os.path.join(d, "kvm-vmm")):
        c["vmm_sha"] = hashlib.sha256(open(os.path.join(d, "kvm-vmm"), "rb").read()).hexdigest()[:16]
    sp = os.path.join(d, "scenario.txt")
    if os.path.exists(sp): c["scenario"] = hashlib.sha256(open(sp, "rb").read()).hexdigest()[:12]
    for k, v in sc.get("tools", {}).items(): c.setdefault(k, v)
    if sc.get("knobs"): c["knobs"] = sc["knobs"]
    date = c.pop("date", None) or datetime.datetime.fromtimestamp(os.path.getmtime(d)).strftime("%Y%m%d-%H%M")
    base = os.path.basename(d); base = re.sub(r"^\d{8}(-\d{4})?-?", "", base)
    name = a.name or (c.get("os") if win else None) or base or "dos"
    rec = {"name": name, "date": date, "kind": "win" if win else "dos", "host": h, "cond": {**c, **conds(a)}}
    if a.note: rec["note"] = a.note
    rec["raw"] = os.path.relpath(d, ROOT).replace("\\", "/") + " (잰 PC 에만)"
    rec["axes"] = axes
    save(rec)

def add(a):
    h = host_now(); date = a.date or datetime.datetime.now().strftime("%Y%m%d-%H%M")
    p = os.path.join(RUNS, f"{date}-{h['id']}-{a.name}.json")
    rec = json.loads(rd(p) or "null") or {"name": a.name, "date": date, "kind": "manual", "host": h,
          "cond": {"commit": git("rev-parse", "--short", "HEAD"), "dirty": bool(git("status", "--short", "--", "src"))}, "axes": {}}
    rec["cond"].update(conds(a))
    if a.note: rec["note"] = a.note
    v = {}
    for x in a.values:
        k, _, n = x.rpartition("=")
        try: v[k] = [float(y) for y in n.split(",")]
        except ValueError: sys.exit(f"[bench-share] «{x}» — 항목=v1,v2,… 꼴이어야 한다")
    ax = rec["axes"].setdefault(a.axis, {"values": {}}); ax["values"].update(v)
    ax["runs"] = [f"r{i+1}" for i in range(max(map(len, ax["values"].values())))]
    save(rec)

# ── 보기 ────────────────────────────────────────────────────────────────────────────────────────────────────────────
def find(q):
    c = [p for p in sorted(glob.glob(os.path.join(RUNS, "*.json"))) if q in os.path.basename(p)]
    if len(c) != 1: sys.exit(f"[bench-share] «{q}» 에 맞는 기록 {len(c)} 개" + "".join("\n  " + os.path.basename(p)[:-5] for p in c))
    return json.loads(rd(c[0]))

def lst(a):
    for p in sorted(glob.glob(os.path.join(RUNS, "*.json"))):
        n = os.path.basename(p)[:-5]
        if not all(w in n for w in a.words): continue
        r = json.loads(rd(p)); c = r["cond"]
        print(f"{n}\n    {r['host']['cpu']} · {r['host']['os']} {r['host']['kernel']} · 빌드 {c.get('commit', '?')}{'+' if c.get('dirty') else ''} · 축 " +
              " · ".join(f"{k}×{len(v['runs'])}" for k, v in r["axes"].items()) + (f"\n    {r['note']}" if r.get("note") else ""))

def flat(r):
    d = {f"호스트 {k}": v for k, v in r["host"].items() if k not in ("id", "filled_later")}
    for k, v in r["cond"].items():
        if k == "knobs": d.update({f"노브 {a}": b for a, b in v.items()})
        else: d[k] = v
    return d

def compare(a):
    cols = []
    for q in a.refs:
        q, _, ax = q.partition(":"); r = find(q)
        if ax and ax not in r["axes"]: sys.exit(f"[bench-share] {q} 에 축 «{ax}» 없음 — 있는 축: {' · '.join(r['axes'])}")
        for x in ([ax] if ax else r["axes"]): cols.append((r, x))
    if a.ratio:
        for r, _ in cols:
            if a.ratio not in r["axes"]: sys.exit(f"[bench-share] {r['date']} {r['name']} 에 기준 축 «{a.ratio}» 없음")
    recs = []
    for r, _ in cols:
        if r not in recs: recs.append(r)
    tag = {id(r): chr(65 + i) for i, r in enumerate(recs)}
    for r in recs: print(f"{tag[id(r)]} = {r['date']} {r['host']['id']} {r['name']}" + (f" — {r['note']}" if r.get("note") else ""))
    if len(recs) > 1:
        fl = [flat(r) for r in recs]; keys = list(dict.fromkeys(k for f in fl for k in f)); same = True
        print("\n조건이 다른 것 (숫자를 잇기 전에 — «?» = 기록에 없음):")
        for k in keys:
            vs = [f.get(k, "?") for f in fl]
            if any(v != vs[0] for v in vs): same = False; print(f"  - {k}: " + " | ".join(f"{tag[id(r)]} {v}" for r, v in zip(recs, vs)))
        if same: print("  없음")
        if len({r["host"]["id"] for r in recs}) > 1 and not a.ratio: print("  ★PC · OS 가 다르다 — 절대값 차이는 우리 코드의 차이가 아니다.  --ratio qkvm (같은 PC 의 대조 축 대비) 도 본다.")
    items = list(dict.fromkeys(k for r, x in cols for k in r["axes"][x]["values"]))
    if a.only: items = [k for k in items if a.only in k]
    def vals(r, x, k): return [v for v in r["axes"][x]["values"].get(k, []) if v is not None]
    print("\n| 항목 | " + " | ".join(f"{tag[id(r)]} {x}" for r, x in cols) + " |\n|---|" + "---|" * len(cols))
    for k in items:
        row, base = [], None
        for r, x in cols:
            v = vals(r, x, k)
            if a.ratio:
                b = vals(r, a.ratio, k); v = [y / st.median(b) for y in v] if b and st.median(b) else []
            if not v: row.append("—"); continue
            m = st.median(v); f = (lambda y: f"{y:.2f}") if a.ratio or abs(m) < 10 else (lambda y: f"{y:,.1f}" if abs(m) < 1000 else f"{y:,.0f}")
            s = f(m) + (f" [{f(min(v))}–{f(max(v))}]" if len(v) > 1 else " (1 판)")
            if base is None: base = v if not row else None
            elif st.median(base):
                over = min(v) <= max(base) and min(base) <= max(v)
                s += f" {m / st.median(base) - 1:+.1%}" + ("" if len(v) < 2 or len(base) < 2 else " ≈" if over else "")
            row.append(s)
        print(f"| {k} | " + " | ".join(row) + " |")
    print("\n중앙값 [최소–최대] · % = 첫 칸 대비 · ≈ = 판 범위가 겹침 (차이라고 말하지 않는다) · ↑ = 클수록 좋음 (나머지는 작을수록)" + (f" · 값 = {a.ratio} 의 몇 배" if a.ratio else ""))
    for r, x in cols:
        if r["axes"][x].get("dropped"): print(f"뺀 판 {tag[id(r)]} {x}: " + " · ".join(r["axes"][x]["dropped"]))

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
sub = ap.add_subparsers(dest="cmd", required=True)
p = sub.add_parser("stamp"); p.add_argument("dir"); p.set_defaults(f=stamp)
p = sub.add_parser("record"); p.add_argument("dir"); p.add_argument("--name"); p.add_argument("--note"); p.add_argument("--cond", action="append")
p.add_argument("--env"); p.add_argument("--here", action="store_true"); p.add_argument("--no-clock-ok", action="store_true"); p.set_defaults(f=record)
p = sub.add_parser("add"); p.add_argument("--name", required=True); p.add_argument("--axis", required=True); p.add_argument("--date"); p.add_argument("--note")
p.add_argument("--cond", action="append"); p.add_argument("values", nargs="+"); p.set_defaults(f=add)
p = sub.add_parser("list"); p.add_argument("words", nargs="*"); p.set_defaults(f=lst)
p = sub.add_parser("compare"); p.add_argument("refs", nargs="+"); p.add_argument("--ratio"); p.add_argument("--only"); p.set_defaults(f=compare)
a = ap.parse_args(); a.f(a)
