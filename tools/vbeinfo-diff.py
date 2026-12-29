#!/usr/bin/env python3
"""tools/vbeinfo-diff.py — VBE 정보 대조: 우리 VGA BIOS ↔ 실 카드 ROM (VBEINFO.COM 덤프 두 벌).

입력 = `tools/tests/device/vbeinfo.c` 가 0xE9 로 낸 로그 둘 (같은 기계, VGA BIOS 만 다르다):
    tools/vbeinfo-diff.py <우리.log> <실ROM.log> [--card cirrus|trio64|virge|voodoo3]

판정 (실 ROM 이 기준 — 우리가 흉내 내는 부품이다):
  ① 4F00 — 버전 · 능력 · 메모리 · 모드 목록 (양방향 차집합).  포인터 필드는 «주소» 라 원래 다르다 → [ptr] 로만 적는다.
  ② 4F01 — 모드마다 ModeInfoBlock 필드 단위 (VBE 3.0 배치).  rc 가 다르면 그것만.  WinFuncPtr 는 [ptr].
  ③ 4F02 뒤 — 4F03 현재 모드 · 4F06 줄 길이 · 4F05 창 위치 · (Cirrus) GR0B.
     ③b 같은 모드에 LFB 비트(D14)를 켠 4F02 — 반환 · 4F03 · 4F05 상태 (LF 줄).
  분류 — 차이 건수에 «안» 세는 것 셋:
     [ptr] 주소 (원래 다르다) · [ver] ROM 의 VBE 판보다 새 판에서만 정의된 필드 (우리가 상위 집합이다 —
     ROM 이 1.2 면 off ≥ 40 과 ModeAttributes 비트 7(LFB)) · [ours+] ROM 이 실패로 답하고 우리는 답하는 호출.
  ④ 자기 정합 (축마다 따로) — 보고한 WinGranularity 가 하드웨어가 실제로 뱅크하는 단위인가
     (Cirrus: GR0B 비트 5 → 16KB, 아니면 4KB) · 4F01 BytesPerScanLine 과 4F06 이 같은가.
     Bolitare 800x600x24 띠가 정확히 ④ 의 첫 항목이었다.
종료 코드: 차이가 없으면 0, 있으면 1.
"""
import re, sys

MI_FIELDS = [   # (off, size, name)
    (0, 2, "ModeAttributes"), (2, 1, "WinAAttributes"), (3, 1, "WinBAttributes"),
    (4, 2, "WinGranularity"), (6, 2, "WinSize"), (8, 2, "WinASegment"), (10, 2, "WinBSegment"),
    (12, 4, "WinFuncPtr"), (16, 2, "BytesPerScanLine"), (18, 2, "XResolution"), (20, 2, "YResolution"),
    (22, 1, "XCharSize"), (23, 1, "YCharSize"), (24, 1, "NumberOfPlanes"), (25, 1, "BitsPerPixel"),
    (26, 1, "NumberOfBanks"), (27, 1, "MemoryModel"), (28, 1, "BankSize"), (29, 1, "NumberOfImagePages"),
    (30, 1, "Reserved30"), (31, 1, "RedMaskSize"), (32, 1, "RedFieldPosition"), (33, 1, "GreenMaskSize"),
    (34, 1, "GreenFieldPosition"), (35, 1, "BlueMaskSize"), (36, 1, "BlueFieldPosition"),
    (37, 1, "RsvdMaskSize"), (38, 1, "RsvdFieldPosition"), (39, 1, "DirectColorModeInfo"),
    (40, 4, "PhysBasePtr"), (44, 4, "OffScreenMemOffset"), (48, 2, "OffScreenMemSize"),
    (50, 2, "LinBytesPerScanLine"), (52, 1, "BnkNumberOfImagePages"), (53, 1, "LinNumberOfImagePages"),
    (54, 1, "LinRedMaskSize"), (55, 1, "LinRedFieldPosition"), (56, 1, "LinGreenMaskSize"),
    (57, 1, "LinGreenFieldPosition"), (58, 1, "LinBlueMaskSize"), (59, 1, "LinBlueFieldPosition"),
    (60, 1, "LinRsvdMaskSize"), (61, 1, "LinRsvdFieldPosition"), (62, 4, "MaxPixelClock"),
]
MI_PTR = {"WinFuncPtr"}
VBI_FIELDS = [
    (0, 4, "Signature"), (4, 2, "Version"), (6, 4, "OemStringPtr"), (10, 4, "Capabilities"),
    (14, 4, "VideoModePtr"), (18, 2, "TotalMemory64K"), (20, 2, "OemSoftwareRev"),
    (22, 4, "OemVendorNamePtr"), (26, 4, "OemProductNamePtr"), (30, 4, "OemProductRevPtr"),
]
VBI_PTR = {"OemStringPtr", "VideoModePtr", "OemVendorNamePtr", "OemProductNamePtr", "OemProductRevPtr"}

def u(b, off, n):
    return int.from_bytes(b[off:off + n], "little")

def load(path):
    vbi = bytearray(512); modes = []; mi = {}; mirc = {}; st = {}; lf = {}; rc00 = None; ended = False
    for raw in open(path, "rb"):
        ln = raw.decode("latin1").rstrip("\r\n")
        m = re.match(r"^VBI ([0-9A-F]{3}) ([0-9A-F]{64})$", ln)
        if m:
            o = int(m.group(1), 16); vbi[o:o + 32] = bytes.fromhex(m.group(2)); continue
        m = re.match(r"^4F00 rc=([0-9A-F]{4})", ln)
        if m: rc00 = int(m.group(1), 16); continue
        m = re.match(r"^ML ((?:[0-9A-F]{4} )+)", ln)
        if m: modes += [int(x, 16) for x in m.group(1).split()]; continue
        m = re.match(r"^MI ([0-9A-F]{4}) rc=([0-9A-F]{4}) ([0-9A-F]{3}) ([0-9A-F]{64})$", ln)
        if m:
            md = int(m.group(1), 16); o = int(m.group(3), 16)
            mi.setdefault(md, bytearray(256))[o:o + 32] = bytes.fromhex(m.group(4))
            mirc[md] = int(m.group(2), 16); continue
        m = re.match(r"^ST ([0-9A-F]{4}) (.*)$", ln)
        if m:
            st[int(m.group(1), 16)] = dict((k, int(v, 16)) for k, v in re.findall(r"(\w+)=([0-9A-F]+)", m.group(2)))
            continue
        m = re.match(r"^LF ([0-9A-F]{4}) (.*)$", ln)
        if m:
            lf[int(m.group(1), 16)] = dict((k, int(v, 16)) for k, v in re.findall(r"(\w+)=([0-9A-F]+)", m.group(2)))
            continue
        if "[VBEINFO] end" in ln: ended = True
    if not ended:
        sys.exit(f"vbeinfo-diff: {path} — '[VBEINFO] end' 가 없다 (탐침이 끝까지 안 돌았다)")
    return dict(vbi=vbi, rc00=rc00, modes=modes, mi=mi, mirc=mirc, st=st, lf=lf)

def hw_gran(card, s):
    if card == "cirrus" and "gr0b" in s:
        return 16 if (s["gr0b"] & 0x20) else 4
    return None

def selfcheck(name, d, card, out):
    bad = 0
    for md, s in sorted(d["st"].items()):
        b = d["mi"].get(md)
        if b is None or s.get("rc") != 0x004F: continue      # 설정이 실패했으면 하드웨어는 앞 모드의 것이다
        g = u(b, 4, 2); hg = hw_gran(card, s)
        if hg is not None and (u(b, 0, 2) & 1) and g and g != hg:
            out.append(f"  [{name}] {md:04X}: 4F01 WinGranularity={g}KB 인데 4F02 뒤 하드웨어는 {hg}KB 로 뱅크한다")
            bad += 1
        if s.get("slrc") == 0x004F and s.get("bpl") != u(b, 16, 2):
            out.append(f"  [{name}] {md:04X}: 4F01 BytesPerScanLine={u(b,16,2):#x} 인데 4F06={s.get('bpl',0):#x}")
            bad += 1
    return bad

def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    card = "cirrus"
    for a in sys.argv[1:]:
        if a.startswith("--card="): card = a.split("=", 1)[1]
    if len(args) != 2:
        sys.exit(__doc__)
    A, R = load(args[0]), load(args[1])
    out = []; ndiff = 0

    out.append("── ① 4F00 ──")
    if A["rc00"] != R["rc00"]:
        out.append(f"  rc  우리={A['rc00']:#06x}  ROM={R['rc00']:#06x}"); ndiff += 1
    for off, n, nm in VBI_FIELDS:
        a, r = u(A["vbi"], off, n), u(R["vbi"], off, n)
        if a != r:
            tag = " [ptr]" if nm in VBI_PTR else ""
            out.append(f"  {nm:<20} 우리={a:#x}  ROM={r:#x}{tag}")
            if not tag: ndiff += 1
    sa, sr = set(A["modes"]), set(R["modes"])
    if sa - sr: out.append("  모드 목록 — 우리만: " + " ".join(f"{m:04X}" for m in sorted(sa - sr))); ndiff += 1
    if sr - sa: out.append("  모드 목록 — ROM 만: " + " ".join(f"{m:04X}" for m in sorted(sr - sa))); ndiff += 1
    out.append(f"  모드 수 우리={len(A['modes'])} ROM={len(R['modes'])}")

    rver = u(R["vbi"], 4, 2)
    v2 = rver >= 0x200
    out.append(f"  (ROM VBE 판 {rver >> 8}.{rver & 0xFF} — {'2.0 이상' if v2 else '1.x: off ≥ 40 · LFB 비트는 [ver]'})")
    out.append("── ② 4F01 (모드별) ──")
    for md in sorted(set(A["mi"]) | set(R["mi"])):
        ra, rr = A["mirc"].get(md), R["mirc"].get(md)
        if ra is None or rr is None:
            continue
        if (ra == 0x004F) != (rr == 0x004F) or ra != rr:
            out.append(f"  {md:04X}: rc 우리={ra:#06x} ROM={rr:#06x}"); ndiff += 1; continue
        if ra != 0x004F: continue
        ba, br = A["mi"][md], R["mi"][md]
        lines = []
        for off, n, nm in MI_FIELDS:
            a, r = u(ba, off, n), u(br, off, n)
            if nm == "ModeAttributes" and not v2:
                a, r = a & ~0x80, r & ~0x80          # 비트 7 = LFB 있음 (VBE 2.0) — [ver]
            if a != r:
                tag = " [ptr]" if nm in MI_PTR else (" [ver]" if (off >= 40 and not v2) else "")
                lines.append(f"      {nm:<22} 우리={a:#x}  ROM={r:#x}{tag}")
                if not tag: ndiff += 1
        if v2 and ba[66:] != br[66:]:
            lines.append("      (예약 66..255 바이트가 다르다)"); ndiff += 1
        if lines:
            out.append(f"  {md:04X} ({u(br,18,2)}x{u(br,20,2)}x{br[25]}):"); out += lines

    out.append("── ③ 4F02 뒤 하드웨어 ──")
    for md in sorted(set(A["st"]) | set(R["st"])):
        a, r = A["st"].get(md), R["st"].get(md)
        if a is None or r is None:
            out.append(f"  {md:04X}: 한쪽만 설정됨 (우리={'예' if a else '아니오'} ROM={'예' if r else '아니오'})"); ndiff += 1; continue
        keys = [k for k in ("rc", "cur", "gr0b", "slrc", "bpl", "px", "lines", "wrc", "win")
                if not (k == "gr0b" and card != "cirrus")]
        notes = []
        # 4F06/4F05 가 실패한 쪽의 값은 쓰레기다 — 상태만 본다.  ROM 실패 · 우리 성공 = [ours+]
        for rk, fk in (("slrc", ("bpl", "px", "lines")), ("wrc", ("win",))):
            if a.get(rk) != 0x004F or r.get(rk) != 0x004F:
                keys = [k for k in keys if k not in fk]
                if a.get(rk) == 0x004F and r.get(rk) != 0x004F:
                    keys = [k for k in keys if k != rk]
                    notes.append(f"{rk}: ROM={r.get(rk,0):#x} 우리=0x4f [ours+]")
        d = [f"{k} 우리={a.get(k,0):#x} ROM={r.get(k,0):#x}" for k in keys if a.get(k) != r.get(k)]
        if d or notes:
            out.append(f"  {md:04X}: " + " · ".join(d + notes))
        if d: ndiff += 1

    out.append("── ③b LFB 비트(D14) 를 켠 4F02 ──")
    if not A["lf"] and not R["lf"]: out.append("  (LF 줄 없음 — 옛 탐침)")
    for md in sorted(set(A["lf"]) | set(R["lf"])):
        a, r = A["lf"].get(md), R["lf"].get(md)
        if a is None or r is None:
            out.append(f"  {md:04X}: 한쪽만 (우리={'예' if a else '아니오'} ROM={'예' if r else '아니오'})"); ndiff += 1; continue
        d = [f"{k} 우리={a.get(k,0):#x} ROM={r.get(k,0):#x}" for k in ("rc", "cur", "wrc") if a.get(k) != r.get(k)]
        if d: out.append(f"  {md:04X}: " + " · ".join(d)); ndiff += 1

    out.append("── ④ 자기 정합 (보고 ↔ 하드웨어) ──")
    sc = selfcheck("우리", A, card, out) + selfcheck("ROM", R, card, out)
    if not sc: out.append("  (어긋남 없음)")
    ndiff += sc

    print("\n".join(out))
    print(f"\n== 차이 {ndiff} 건 (포인터 [ptr] 제외) ==")
    sys.exit(1 if ndiff else 0)

if __name__ == "__main__":
    main()
