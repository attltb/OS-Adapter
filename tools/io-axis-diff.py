#!/usr/bin/env python3
"""io-axis-diff.py — 우리 축 ↔ 86Box 축 포트 I/O 스트림 대조.

같은 스냅샷에서 출발한 두 축이 «다른 분기로 가는가 · 우리가 못 다루는 포트를
밟는가» 를 묻는 도구.  입력은 두 로그:

    우리   DBG_CLASSES=IO            → `[IO ] [f000:cb1d] outb(64, ad)`
    오라클 OSA86_IOLOG=1 (86Box)         → `[F000:0000CB1D] (0,1,0001) outb(0064, AD)`

★세 가지 규율이 이 파일의 존재 이유다(전부 실측으로 데인 것):

1. **인덱스 고정 비교는 첫 인터럽트에서 무너진다.**  두 축은 같은 폴링 루프의
   다른 회차에서 인터럽트를 받는다 — 그건 정상 지터지 분기 갈림이 아니다.
   그래서 difflib 로 **정렬**한 뒤, 정렬된 자리에서만 값을 묻는다.

2. **오라클 로그의 첫 수천 줄은 게스트가 아니다.**  86Box 의 스냅샷 로더는
   장치 상태를 레지스터 쓰기로 재생하므로, `[osa_snap] loaded ` 이후부터
   잘라야 한다.  안 자르면 «접근 #0 부터 갈린다» 는 헛것을 본다.

3. **부재를 결함으로 읽지 마라.**  우리 IO 로그는 어플라이언스 시리얼을 타면서
   줄이 깨진다(실측: 67k 줄에 125줄이 `[IO ]` → `[IO]`).  한 줄만 놓쳐도 그
   ATAPI 패킷이 통째로 사라져 «오라클엔 있는 읽기가 우리엔 없다» 로 보인다.
   그래서 파서가 깨진 형태를 받아 주고, 패킷은 **A0 명령에 앵커**해서 모은다.

4. **같은 국면을 재고 있는지부터 묻는다.**  두 축이 서로 다른 지점에 서 있으면 그
   diff 는 장치 갭이 아니라 진행도 차이를 잰다 — 실측 2026-08-12: 우리는 처녀 CMOS
   때문에 F1 프롬프트에서 대기 중, 오라클은 POST 완주 상태였고 PCI 갭이 27 → 474 로
   부풀었다.  그래서 모든 모드가 **양축의 진행 마커(포트 0x80/0xE1)로 공통 창을
   잘라** 놓고 시작한다 (`--full` 로 끔).

5. **어느 축인지를 로그가 말한다.**  낡은 오라클 바이너리·다른 머신·다른 ini 를
   비교하고 있었다는 건 로그를 열어 보고 나서야 알았다 — 이제 양축 헤더를 읽어
   비교 가능한 쌍인지 먼저 판정한다.

사용:
    tools/io-axis-diff.py phase <ours.log> <oracle.log>   # ★먼저 이걸로: 각 축이 어디까지 갔나 + 공통 창
    tools/io-axis-diff.py align <ours.log> <oracle.log>   # 분기 · 값 불일치 · 미구현 포트
    tools/io-axis-diff.py pci   <ours.log> <oracle.log>   # PCI config 접근을 (BDF,reg,폭)→값집합 으로
    tools/io-axis-diff.py atapi <ours.log> <oracle.log>   # 2차 IDE 를 ATAPI 대화로 디코드
    tools/io-axis-diff.py stat  <ours.log> <oracle.log>   # ATA 상태 레지스터 분포
    (공통 옵션: --full = 공통 창으로 자르지 않고 전량)
"""
import collections
import difflib
import re
import sys

# `[IO ]` / `[IO]` 둘 다 받는다 — 규율 3.
#
# ★CS 는 1~4 자리다.  우리 emitter 는 세그먼트를 0-패딩하지 않아서 `[c71:6adb]`
# 처럼 3 자리로 찍히는데(오라클은 늘 `[0C71:...]`), 여기가 `{4}` 였던 동안 그 줄들은
# 매치에 실패해 **조용히 사라졌다** — 실측 2026-08-13: 우리 사건 305,532 개, 그중에
# PCI 를 열거하는 세그먼트 0C71 이 통째로.  그래서 pci 모드가 우리 접근을 17,187 건이
# 아니라 354 건으로 세고 「오라클만 전 버스를 스캔한다」는 8,485 개짜리 가짜 갭을
# 만들어 냈다.  ★파서가 못 읽은 줄은 «없는 접근» 과 구별되지 않는다 — 규율 3 의
# 다른 얼굴이다.
OURS = re.compile(r"^\[IO ?\]\s*\[([0-9a-f]{1,4}):([0-9a-f]+)\] "
                  r"(in|out)\s?([bwl])\(([0-9a-f]+)(?:,\s*([0-9a-f]+))?\)"
                  r"(?:\s*=\s*([0-9a-f]+))?", re.I)
ORCL = re.compile(r"^\[([0-9A-F]{4}):([0-9A-F]+)\]\s+\([^)]*\)\s+"
                  r"(in|out)\s?([bwl])\(([0-9A-F]+)(?:,\s*([0-9A-F]+))?\)"
                  r"(?:\s*=\s*([0-9A-F]+))?", re.I)
ORCL_ANCHOR = "[osa_snap] loaded "        # 규율 2

# 연속 동일 줄 억제 마커 — 양축이 같은 문구를 쓴다(86Box 86box.c pclog_ex,
# 우리 src/tools/serial.c).  줄 어디에 있어도 잡도록 search 로 쓴다.
REPEATS = re.compile(r"^\*\*\* (\d+) repeats \*\*\*")

# 자유 구동 상태 레지스터 — 값이 곧 시계라 대조에서 접는다.
FOLD = {0x3da, 0x3ba}


def load(path, oracle):
    """→ [(cs, ip, op, width, port, value, unclaimed, rep)]

    rep = 그 줄이 대신하는 사건 수(연속 동일 줄 억제 마커를 합산한 값, 최소 1).
    """
    rx = ORCL if oracle else OURS
    # 규율 2 는 «스냅샷을 실은 오라클 로그» 를 전제한다.  콜드 부팅 로그엔 그 앵커가
    # 아예 없어서, 그대로 두면 파서가 영원히 무장되지 않고 **사건 0개**를 조용히
    # 돌려준다 — 도구가 «차이 없음» 처럼 보이는 최악의 실패 모드다.  없으면 처음부터
    # 읽되, 그 사실을 말한다.
    armed = not oracle
    if oracle:
        with open(path, errors="ignore") as f:
            armed = not any(ORCL_ANCHOR in ln for ln in f)
        if armed:
            print(f"io-axis-diff: {path} 에 '{ORCL_ANCHOR}' 가 없다 — 콜드 부팅 로그로 보고 "
                  f"처음부터 읽는다(스냅샷 재생 구간 없음).", file=sys.stderr)
    out = []
    last_was_event = False
    for line in open(path, errors="ignore"):
        if not armed:
            if ORCL_ANCHOR in line:
                armed = True
            continue
        # 규율 4 — `*** N repeats ***` 를 펼친다, 양축 모두.
        #
        # 두 축이 같은 억제 규칙을 쓴다(86Box pclog_ex / 우리 serial.c): 연속 동일
        # 줄은 한 줄 + 마커로 접힌다.  마커를 «못 읽는 줄» 로 흘리면 그 사건들이
        # 통째로 사라진 스트림을 비교하게 된다 — 실측 2026-08-12, 오라클 로그 한
        # 줄이 98,370건을 대신하고 있었다.  ★한 번 접힌 줄은 «직전 파싱된 사건 N개»
        # 와 정확히 같은 뜻이므로 그대로 복제하면 원본 스트림이 복원된다.
        mr = REPEATS.match(line)
        if mr:
            # ★직전 줄이 «우리가 담은 사건» 일 때만 센다.  접은 포트(0x3BA)나 파싱
            #   못 한 줄 뒤의 마커는 그 줄의 반복이지 out[-1] 의 반복이 아니다.
            #
            # ★펼쳐서 복제하지 **않는다** — 런 길이를 마지막 필드에 실어 둔다.
            #   실측 2026-08-12: 오라클의 POST 로그 1.65M 줄은 펼치면 3억 2749만
            #   사건이다(우리 500만).  리스트로 만들면 GB 단위고 difflib 은 못 돈다.
            #   그리고 정렬(align)에는 접힌 편이 옳다 — 같은 폴링 루프를 두 축이 몇
            #   바퀴 돌았나는 «다른 코드 경로» 가 아니다.  횟수가 필요한 소비자
            #   (stat 등)는 이 필드로 가중치를 준다.
            if last_was_event and out:
                e = out[-1]
                out[-1] = e[:7] + (e[7] + int(mr.group(1)),)
            continue
        m = rx.match(line)
        if not m:
            last_was_event = False
            continue
        cs, ip, op, w, port, wval, rval = m.groups()
        p = int(port, 16)
        if p in FOLD:
            last_was_event = False
            continue
        last_was_event = True
        v = int(((wval if op.lower() == "out" else rval) or "0"), 16)
        out.append((int(cs, 16), int(ip, 16), op.lower(), w.lower(), p, v,
                    "unclaimed" in line, 1))      # 마지막 = 런 길이(억제 마커 포함)
    return out


# ── 축의 정체 ──────────────────────────────────────────────────────────────
#
# 규율 5.  86Box 는 로그 선두에 자기 정체를 이미 찍는다(에뮬레이터 경로 · cfg 경로).
# 우리 쪽은 vmm_main 이 `[axis] ours ...` 한 줄을 찍는다.  둘을 나란히 놓고 «이 둘이
# 비교 가능한 쌍인가» 를 먼저 답한다 — 이번 세션에 낡은 오라클 바이너리와 제품 머신
# 설정을 비교하며 시간을 태운 바로 그 자리다.
OURS_AXIS = re.compile(r"^\[axis\]\s+(.*)$")
ORCL_EMUPATH = re.compile(r"^# Emulator path:\s*(.*)$")
ORCL_CFGPATH = re.compile(r"^# Configuration file:\s*(.*)$")


def axis_id(path, oracle):
    """→ {키: 값} — 로그가 자기 자신에 대해 말하는 것."""
    info = {}
    with open(path, errors="ignore") as f:
        for i, line in enumerate(f):
            if i > 4000:
                break
            if oracle:
                m = ORCL_EMUPATH.match(line)
                if m:
                    binp = m.group(1).strip() + "86Box"
                    info["binary"] = binp
                    try:
                        import os, time
                        info["binary_mtime"] = time.strftime(
                            "%m-%d %H:%M", time.localtime(os.path.getmtime(binp)))
                    except OSError:
                        info["binary_mtime"] = "?"
                m = ORCL_CFGPATH.match(line)
                if m:
                    info["cfg"] = m.group(1).strip()
            else:
                m = OURS_AXIS.match(line)
                if m:
                    for kv in m.group(1).split():
                        if "=" in kv:
                            k, v = kv.split("=", 1)
                            info[k] = v
    return info


def print_axes(ai, bi):
    fmt = lambda d: "  ".join(f"{k}={v}" for k, v in d.items()) if d else None
    print("── 축의 정체 ──")
    print(f"   우리   {fmt(ai) or '(헤더 없음 — [axis] 줄이 없는 낡은 빌드의 로그다)'}")
    print(f"   오라클 {fmt(bi) or '(헤더 없음)'}")
    warn = []
    if ai.get("machine") and bi.get("cfg") and "p65up5" in ai["machine"] and \
       "86session" not in bi.get("cfg", ""):
        pass
    if ai.get("ini") and bi.get("cfg"):
        # 오라클 cfg 는 build/86session/<name>/vm/86box.cfg — ini 이름이 세션명에 실린다.
        stem = ai["ini"].split("/")[-1].replace(".ini", "")
        if stem and stem not in bi["cfg"]:
            warn.append(f"ini 가 달라 보인다: 우리 '{ai['ini']}' vs 오라클 cfg '{bi['cfg']}'")
    if warn:
        for w in warn:
            print(f"   ⚠ {w}")
    print()


# ── 진행 마커 · 공통 창 ────────────────────────────────────────────────────
#
# 규율 4.  실 BIOS 축의 진행은 화면이 아니라 포트 0x80(POST 코드)과, 이 Award ROM 의
# 두 번째 체크포인트 포트 0xE1 이 말한다.  스냅샷에서 출발한 런엔 그 마커가 아예
# 없을 수 있고(POST 를 이미 지났다), 그때는 «마커 없음» 을 그대로 말하고 자르지 않는다.
PROGRESS_PORTS = (0x80, 0xE1)


def progress(ev):
    """→ [(사건인덱스, 포트, 값)] — 연속 중복은 접는다."""
    out = []
    for i, x in enumerate(ev):
        if x[2] == "out" and x[4] in PROGRESS_PORTS:
            if out and out[-1][1] == x[4] and out[-1][2] == x[5]:
                continue
            out.append((i, x[4], x[5]))
    return out


def common_window(a, b):
    """양축 POST 코드열의 공통 접두를 찾아 자를 사건 인덱스를 돌려준다.

    (ia, ib, 설명).  마커가 없거나 첫 마커부터 갈리면 자르지 않는다.

    ★포트 0x80 만 쓴다.  0xE1 체크포인트를 섞으면 두 축이 같은 POST 단계 안에서
    체크포인트를 다른 횟수로 찍는 것만으로 «갈렸다» 가 되어 창이 엉뚱하게 짧아진다
    (실측: 0x80 코드열이 be…63 ff 로 완전히 같은 런에서 창이 #517 로 잘렸다).
    """
    pa = [x for x in progress(a) if x[1] == 0x80]
    pb = [x for x in progress(b) if x[1] == 0x80]
    if not pa or not pb:
        return len(a), len(b), "POST 코드 없음 — 자르지 않는다(스냅샷 출발 런일 것)"
    n = 0
    while n < len(pa) and n < len(pb) and pa[n][1:] == pb[n][1:]:
        n += 1
    if n == 0:
        return len(a), len(b), (f"첫 POST 코드부터 갈린다 "
                                f"(우리 {pa[0][2]:02x} / 오라클 {pb[0][2]:02x})")
    if n == len(pa) and n == len(pb):
        return len(a), len(b), (f"POST 코드열이 끝까지 같다 ({n}개, 마지막 "
                                f"{pa[-1][2]:02x}) — 자를 것이 없다")
    last = pa[n - 1]
    ia = pa[n][0] if n < len(pa) else len(a)
    ib = pb[n][0] if n < len(pb) else len(b)
    na = f"{pa[n][2]:02x}" if n < len(pa) else "(끝)"
    nb = f"{pb[n][2]:02x}" if n < len(pb) else "(끝)"
    return ia, ib, (f"공통 POST 코드 {n}개, 마지막 = {last[2]:02x} "
                    f"(우리 #{ia} / 오라클 #{ib} 까지) — 그 다음: 우리 {na} / 오라클 {nb}")


def cmd_phase(a, b):
    pa, pb = progress(a), progress(b)
    def fmt(p):
        return " ".join(f"{v:02x}" for _, port, v in p if port == 0x80) or "(없음)"
    print("── 포트 0x80 POST 코드열 ──")
    print(f"   우리   {fmt(pa)[-240:]}")
    print(f"   오라클 {fmt(pb)[-240:]}")
    e1a = [v for _, port, v in pa if port == 0xE1]
    e1b = [v for _, port, v in pb if port == 0xE1]
    if e1a or e1b:
        print("\n── 포트 0xE1 체크포인트 (이 Award ROM) — 마지막 24개 ──")
        print("   우리   " + " ".join(f"{v:02x}" for v in e1a[-24:]))
        print("   오라클 " + " ".join(f"{v:02x}" for v in e1b[-24:]))
    ia, ib, why = common_window(a, b)
    print(f"\n── 공통 창 ──\n   {why}")
    print(f"   우리 사건 {len(a)} 중 {ia} · 오라클 {len(b)} 중 {ib}")


# ── PCI config ─────────────────────────────────────────────────────────────
#
# 0xCF8 래치 + 0xCFC..0xCFF 를 (BDF, reg, 폭) → 관측된 값 집합으로 접는다.
# ★생 스트림 diff 로는 이 층이 안 보인다: 같은 레지스터를 두 축이 다른 횟수·다른
# 순서로 읽어도 «무엇을 답했나» 는 같을 수 있고, 그 반대도 마찬가지다.  36 → 27 → 22
# 로 좁혀 온 갭 표가 이 모드의 산출물이다 (docs/oracle/ORACLE-86BOX.md).
def pci_decode(ev):
    latch, out = 0, []
    for x in ev:
        cs, ip, op, w, port, v, _unc, rep = x
        if port == 0x0CF8:
            if op == "out":
                latch = v
            continue
        if 0x0CFC <= port <= 0x0CFF:
            if not (latch & 0x80000000):
                continue
            bus, dev, fn = (latch >> 16) & 0xFF, (latch >> 11) & 0x1F, (latch >> 8) & 0x07
            reg = (latch & 0xFC) | (port - 0x0CFC)
            out.append((op, w, bus, dev, fn, reg, v, rep))
    return out


def cmd_pci(a, b):
    da, db = pci_decode(a), pci_decode(b)
    print(f"PCI config 접근: 우리 {len(da)} 건 / 오라클 {len(db)} 건\n")

    def reads(ev):
        d = {}
        for op, w, bus, dev, fn, reg, v, _rep in ev:
            if op != "in":
                continue
            d.setdefault((bus, dev, fn, reg, w), set()).add(v)
        return d

    ra, rb = reads(da), reads(db)
    keys = sorted(set(ra) | set(rb))
    print("BDF        reg  폭   우리            오라클")
    diff = 0
    for k in keys:
        bus, dev, fn, reg, w = k
        va, vb = sorted(ra.get(k, [])), sorted(rb.get(k, []))
        if va == vb:
            continue
        diff += 1
        fa = ",".join(f"{x:02x}" for x in va[:4]) if va else "(없음)"
        fb = ",".join(f"{x:02x}" for x in vb[:4]) if vb else "(없음)"
        print(f"{bus:02x}:{dev:02x}.{fn}  {reg:02x}   {w}   {fa:<15} {fb}")
    print(f"\n다른 항목 {diff} 개 / 전체 {len(keys)}")


def cmd_align(a, b):
    b = b[:max(len(a) * 3, 4096)]          # 오라클은 훨씬 멀리 갔다; 탐색 범위를 묶는다
    key = lambda x: (x[2], x[3], x[4])     # CS:IP 제외 — 규율 1
    sm = difflib.SequenceMatcher(None, [key(x) for x in a], [key(x) for x in b],
                                 autojunk=False)
    same, vdiff, first = collections.Counter(), collections.Counter(), {}
    only_ours, only_orcl = [], []
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal":
            for k in range(i2 - i1):
                x, y = a[i1 + k], b[j1 + k]
                same[x[4]] += 1
                if x[5] != y[5]:
                    vdiff[x[4]] += 1
                    first.setdefault(x[4], (i1 + k, x[2] + x[3], x[5], y[5], x[0], x[1]))
        if tag in ("delete", "replace") and i2 - i1 >= 4:
            only_ours.append((i1, i2, a[i1:i1 + 3]))
        if tag in ("insert", "replace") and j2 - j1 >= 4:
            only_orcl.append((j1, j2, b[j1:j1 + 3]))

    print(f"정렬: 우리 {len(a)} · 오라클(앞부분) {len(b)} · 일치 {sum(same.values())}\n")
    print("1) 값 불일치 — 경로가 일치하는 접근에서만.  판정자는 «전량»이다:")
    if not vdiff:
        print("   없음")
    for p, c in vdiff.most_common(12):
        i, op, av, bv, cs, ip = first[p]
        print(f"   port {p:03x}  {'★전량' if c == same[p] else '일부'} {c}/{same[p]}"
              f"   첫 사례 #{i} {cs:04x}:{ip:05x} {op} ours={av:02x} oracle={bv:02x}")

    print("\n2) 한쪽만 실행한 구간 (>=4 접근) — 인터럽트 시점 차이면 정상:")
    for i1, i2, ex in only_ours[:5]:
        print(f"   우리만  #{i1}..{i2} ({i2-i1}) " +
              " ".join(f"{x[0]:04x}:{x[1]:x} {x[2]}{x[3]}({x[4]:03x})={x[5]:02x}" for x in ex))
    for j1, j2, ex in only_orcl[:5]:
        print(f"   오라클만 #{j1}..{j2} ({j2-j1}) " +
              " ".join(f"{x[0]:04x}:{x[1]:x} {x[2]}{x[3]}({x[4]:03x})={x[5]:02x}" for x in ex))

    unc = collections.Counter(x[4] for x in a if x[6])
    print("\n3) 우리가 unclaimed 로 답한 포트:")
    if not unc:
        print("   없음")
    for p, c in unc.most_common():
        peer = [x for x in b if x[4] == p]
        rd = [x for x in peer if x[2] == "in"]
        print(f"   {p:03x} ×{c}  — 오라클도 같은 포트 {len(peer)}회"
              + (f", 읽기 {len(rd)}회 값 {sorted({x[5] for x in rd})}" if rd
                 else ", 읽기 없음(쓰기뿐 → 무해)"))


IDE2 = range(0x170, 0x178)
NAME = {0x171: "ERR/FEAT", 0x172: "IREASON", 0x173: "LBA0",
        0x174: "BCNT_L", 0x175: "BCNT_H", 0x176: "DRVSEL"}


def statbits(v):
    return "|".join(n for m, n in ((0x80, "BSY"), (0x40, "DRDY"), (0x20, "DF"),
                                   (0x10, "DSC"), (0x08, "DRQ"), (0x01, "ERR"))
                    if v & m) or "-"


def cmd_atapi(recs, tag, limit):
    """2차 IDE 를 ATAPI 대화로 — 생 값 diff 는 단계마다 의미가 달라 못 읽는다."""
    out, pkt, armed = [], [], False
    for x in recs:
        p, v, op = x[4], x[5], x[2]
        if p not in IDE2:
            continue
        if p == 0x177 and op == "out":
            armed = (v == 0xA0)          # 패킷은 A0 에 앵커 — 규율 3
            pkt = []
            out.append(f"CMD  {v:02x}" + (" (PACKET)" if v == 0xA0 else ""))
        elif p == 0x177:
            out.append(f"stat {v:02x} {statbits(v)}")
        elif p == 0x170 and op == "out" and armed:
            pkt.append(v)
            if len(pkt) == 6:
                b = []
                for w in pkt:
                    b += [w & 0xff, w >> 8]
                lba = (b[2] << 24) | (b[3] << 16) | (b[4] << 8) | b[5]
                out.append(f"packet op={b[0]:02x}" +
                           (f" READ10 lba={lba} n={(b[7] << 8) | b[8]}" if b[0] == 0x28 else ""))
                pkt, armed = [], False
        elif p == 0x170 and op == "in":
            if out and out[-1].startswith("data x"):
                out[-1] = f"data x{int(out[-1][6:]) + 1}"
            else:
                out.append("data x1")
        elif p == 0x172 and op == "in":
            out.append(f"ireason {v:02x} " + ("CoD " if v & 1 else "data ")
                       + ("dev->host" if v & 2 else "host->dev"))
        elif op == "out":
            out.append(f"{NAME.get(p, p)} <- {v:02x}")
        else:
            out.append(f"{NAME.get(p, p)} = {v:02x}")
        if len(out) >= limit:
            break
    print(f"── {tag} ──")
    prev, run = None, 0
    for line in out:
        if line == prev:
            run += 1
            continue
        if run:
            print(f"     ... x{run + 1}")
            run = 0
        print("  " + line)
        prev = line
    if run:
        print(f"     ... x{run + 1}")


def cmd_stat(recs, tag):
    h = collections.Counter()
    for x in recs:                      # 런 길이로 가중 — 접힌 줄도 제 몫을 센다
        if x[4] == 0x177 and x[2] == "in":
            h[x[5]] += x[7]
    print(f"── {tag}: 0x177 (2차 IDE 상태) 읽기 분포")
    for v, c in h.most_common(8):
        print(f"     {v:02x}  {statbits(v):<22} {c:6}회")


if __name__ == "__main__":
    argv = [x for x in sys.argv[1:] if x != "--full"]
    full = len(argv) != len(sys.argv) - 1
    if len(argv) < 3:
        sys.exit(__doc__)
    mode, ours_p, orcl_p = argv[0], argv[1], argv[2]
    ours, orcl = load(ours_p, False), load(orcl_p, True)

    print_axes(axis_id(ours_p, False), axis_id(orcl_p, True))

    if mode != "phase" and not full:
        ia, ib, why = common_window(ours, orcl)
        print(f"공통 창으로 자름: {why}   (--full 로 전량)\n")
        ours, orcl = ours[:ia], orcl[:ib]

    if mode == "phase":
        cmd_phase(ours, orcl)
    elif mode == "pci":
        cmd_pci(ours, orcl)
    elif mode == "align":
        cmd_align(ours, orcl)
    elif mode == "atapi":
        lim = int(argv[3]) if len(argv) > 3 else 60
        cmd_atapi(ours, "우리 축", lim)
        cmd_atapi(orcl, "86Box", lim)
    elif mode == "stat":
        cmd_stat(ours, "우리 축")
        print()
        cmd_stat(orcl, "86Box")
    else:
        sys.exit(__doc__)
