#!/usr/bin/env python3
"""osab-probe.py <축> <출력.tsv> [주기 s] — 도는 osab 판을 밖에서 잰다 (대조 벤치 조사 · docs/cpu/BENCH-COMPARISON.md §8).

주기마다 한 줄: 호스트 단조 시각 · vCPU 스레드 CPU s · 나머지 스레드 CPU s (스레드별 상위 3) ·
  [QEMU] KVM vCPU 누적 통계 (QMP query-stats) — 우리 축은 VMM 로그의 [kstat] 줄 (KSTAT_PERIOD) 이 같은 값.
그리고 perf stat -t <vCPU> 로 게스트 / 호스트 사이클 · 명령어 (<출력>.perf).  대상 프로세스가 끝나면 끝난다.
"""
import json, os, subprocess, sys, time
ax, out = sys.argv[1], sys.argv[2]
per = float(sys.argv[3]) if len(sys.argv) > 3 else 5.0
ROOT = os.path.dirname(os.path.abspath(__file__)) + "/../../.."
def pid_of(name):
    for _ in range(600):
        r = subprocess.run(["pgrep", "-n", "-x", name], capture_output=True, text=True).stdout.split()
        if r: return int(r[0])
        time.sleep(0.5)
    sys.exit("osab-probe: 프로세스 없음 " + name)
SOCK = ROOT + "/build/" + os.environ.get("OSAB_PROBE_B", "xpbench") + "/qrun/qmp.sock"   # osab-run 의 $B/qrun (w98 · w98v = w98bench)
if ax.startswith("ours"):
    pid = pid_of("kvm-vmm"); vtid = pid          # vCPU = 메인 스레드 (cpu_pin.c)
    cmd = None
else:
    pid = pid_of("qemu-system-i38")   # comm 은 15 자로 잘린다
    for _ in range(100):
        if os.path.exists(SOCK): break
        time.sleep(0.1)
    sys.path.insert(0, ROOT + "/tools"); import qmpc
    def cmd(c, a=None):   # ★한 번 묻고 끊는다 — QMP 소켓은 한 번에 한 접속이라 붙잡으면 하니스의 화면 찍기가 막힌다
        for _ in range(20):
            try:
                q = qmpc.conn(SOCK); r = q(c, a); del q   # 소켓은 참조가 사라지면 닫힌다
                return r
            except OSError: time.sleep(0.2)
        raise OSError("QMP 접속 실패")
    vtid = cmd("query-cpus-fast")["return"][0]["thread-id"]
perf = subprocess.Popen(["perf", "stat", "-t", str(vtid), "-x,", "-I", str(int(per * 1000)), "-o", out + ".perf",
                         "-e", "cycles:G,instructions:G,cycles:H,instructions:H"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
HZ = os.sysconf("SC_CLK_TCK")
def threads():
    d = {}
    try:
        for t in os.listdir(f"/proc/{pid}/task"):
            try:
                s = open(f"/proc/{pid}/task/{t}/stat").read(); c = s[s.rfind(")") + 2:].split()
                name = s[s.find("(") + 1:s.rfind(")")]
                d[int(t)] = (name, (int(c[11]) + int(c[12])) / HZ)
            except OSError: pass
    except OSError: return None
    return d
with open(out, "w") as f:
    f.write(f"# axis={ax} pid={pid} vcpu_tid={vtid} period={per}\n")
    prev = threads() or {}
    while True:
        time.sleep(per)
        cur = threads()
        if cur is None: break
        t = time.monotonic()
        dv = cur.get(vtid, ("", 0))[1] - prev.get(vtid, ("", 0))[1]
        oth = sorted(((cur[k][1] - prev.get(k, ("", 0))[1], cur[k][0], k) for k in cur if k != vtid), reverse=True)
        line = f"t={t:.3f}\tvcpu={dv:.2f}\tothers={sum(x[0] for x in oth):.2f}\ttop=" + ";".join(f"{n}/{k}:{c:.2f}" for c, n, k in oth[:3])
        if cmd:
            try:
                r = cmd("query-stats", {"target": "vcpu", "providers": [{"provider": "kvm"}]})["return"]
                st = {s["name"]: s["value"] for s in r[0]["stats"] if isinstance(s["value"], int)}
                line += "\tkstat=" + json.dumps(st, separators=(",", ":"))
            except Exception as e:
                line += f"\tkstat_err={e}"
        f.write(line + "\n"); f.flush()
        prev = cur
perf.terminate()
