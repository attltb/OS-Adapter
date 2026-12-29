#!/usr/bin/env python3
"""시작점 ini 한 장 → 카드 3 종 × BIOS 2 축 = 6 개 방에 사본.

    tools/ini-fanout.py <base.ini> [--out <분류 디렉터리>] [--force]

    예) tools/ini-fanout.py experiments/ini/msdos/cirrus/install.ini --force
        → experiments/ini/msdos/{cirrus,cirrus-real,trio64,trio64-real,virge,virge-real}/install.ini

--out 을 안 주면 base 가 있는 디렉터리가 분류 디렉터리다(base 가 이미 방 안에 있으면 그 위).
방마다 바뀌는 것은 둘뿐이다:
  - [machine] 의 video · system_bios · video_bios — 셋을 지우고 video 자리에 다시 쓴다
    (-real 방만 system_bios = real · video_bios = real).  나머지 키·주석·name 은 그대로.
  - [experiment] description 의 카드 표기와 BIOS 표기 — 아는 표기를 그 방의 표기로 바꾼다.
    없으면 끝에 «(카드 · BIOS)» 를 붙인다.
첫 줄 경로 머리말(«; experiments/ini/.../<이름>») 은 그 방의 경로로 고친다.  그 밖의 머리말·주석 안의 카드·BIOS 언급은 고치지 않고 경고로 줄 번호만 찍는다 — 뜻이 카드마다 다를 수
있어서(드라이버 설치 단계 등) 손으로 본다.  이미 있는 파일은 --force 없이는 덮어쓰지 않는다.
"""
import os, re, sys

CARDS = [  # (방 접두, video 슬롯의 장치 — tools/devspec.py, description 표기)
    ("cirrus", "cirrus_gd5446", "Cirrus GD5446"),
    ("trio64", "s3_trio64", "S3 Trio64"),
    ("virge", "s3_virge_dx", "S3 ViRGE"),
]
BIOS = {False: "SeaBIOS + 자체 VBIOS", True: "실 BIOS + 실 VBIOS"}
ROOMS = {f"{p}{'-real' if r else ''}": (vc, lab, r) for p, vc, lab in CARDS for r in (False, True)}

# description 안에서 알아보는 표기 (긴 것부터)
CARD_RE = re.compile(r"S3 ViRGE/DX|S3 ViRGE|S3 Trio64|Cirrus GD5446|Cirrus GD54xx")
BIOS_RE = re.compile(r"SeaBIOS \+ 자체 VBIOS|SeaBIOS \+ 실 [^ )·]+ VBIOS|실 BIOS \+ 실 [^ )·]+ VBIOS|실 BIOS \+ 실 VBIOS|SeaBIOS|실 BIOS")
# 주석에서 경고할 언급
WARN_RE = re.compile(r"cirrus|gd54|trio64|virge|seabios|실 BIOS|실 VBIOS|자체 VBIOS|realbios|system_bios|video_bios", re.I)
BOOT_KEYS = ("video", "system_bios", "video_bios")


def key_of(line):
    m = re.match(r"\s*([A-Za-z_][A-Za-z0-9_.]*)\s*=", line)
    return m.group(1) if m else None


def fanout(lines, vc, card_lab, real):
    out, warns = [], []
    sec, desc_done = None, False
    # [machine] 의 video 줄 자리에 쓴다 — 그 줄의 «키 = » 폭을 따른다.  video 가 없는 시작점 (기본 카드에 기댄 판) 은 첫 키 뒤.
    boot_sec, anchor, width, s = "[machine]", None, None, None
    for ln in lines:
        if ln.strip().startswith("["):
            s = ln.strip()
        elif s == boot_sec and key_of(ln) and (anchor is None or key_of(ln) == "video"):
            anchor = key_of(ln)
            width = max(len(re.match(r"\s*\w+\s*", ln).group(0)), len("system_bios "))
    if anchor is None:
        sys.exit("ini-fanout: [machine] 이 없다")

    def kv(k, v):
        return f"{k.ljust(width)}= {v}\n"

    for i, ln in enumerate(lines, 1):
        st = ln.strip()
        if st.startswith("["):
            sec = st
        k = key_of(ln)
        if sec == boot_sec and (k in BOOT_KEYS or k == anchor):
            if k == anchor != "video":
                out.append(ln)
            if k == anchor:
                if real:
                    out += [kv("system_bios", "real"), kv("video_bios", "real")]
                out.append(kv("video", vc))
            continue
        if sec == "[experiment]" and k == "description" and not desc_done:
            desc_done = True
            head, val = ln.split("=", 1)
            val = val.rstrip("\n")
            new, nc = CARD_RE.subn(card_lab, val)
            new, nb = BIOS_RE.subn(BIOS[real], new)
            if nc == 0 and nb == 0:
                new = f"{new.rstrip()} ({card_lab} · {BIOS[real]})"
            elif nc == 0 or nb == 0:
                warns.append(f"{i}: description 에 {'카드' if nc == 0 else 'BIOS'} 표기가 없다 — 손으로 넣어라")
            out.append(f"{head}={new}\n")
            continue
        if st.startswith(";") and WARN_RE.search(st):
            warns.append(f"{i}: {st[:100]}")
        out.append(ln)
    return out, warns


def main():
    args = sys.argv[1:]
    force = "--force" in args
    args = [a for a in args if a != "--force"]
    out_dir = None
    if "--out" in args:
        j = args.index("--out")
        out_dir = args[j + 1]
        del args[j:j + 2]
    if len(args) != 1:
        sys.exit(__doc__)
    base = args[0]
    if out_dir is None:
        out_dir = os.path.dirname(base) or "."
        if os.path.basename(out_dir) in ROOMS:
            out_dir = os.path.dirname(out_dir)
    lines = open(base, encoding="utf-8").readlines()
    name = os.path.basename(base)

    targets = [os.path.join(out_dir, room, name) for room in ROOMS]
    exist = [t for t in targets if os.path.exists(t) and os.path.abspath(t) != os.path.abspath(base)]
    if exist and not force:
        sys.exit("ini-fanout: 이미 있다 (--force 로 덮어쓰기):\n  " + "\n  ".join(exist))

    warns = None
    for room, (vc, lab, real) in ROOMS.items():
        out, w = fanout(lines, vc, lab, real)
        warns = warns if warns is not None else w
        t = os.path.join(out_dir, room, name)
        os.makedirs(os.path.dirname(t), exist_ok=True)
        # 첫 줄이 «; <경로>/<이름>» 머리말이면 그 방의 경로로
        if out and re.match(r";\s*\S*/" + re.escape(name) + r"\s*$", out[0]):
            out[0] = f"; {os.path.relpath(t)}\n"
        with open(t, "w", encoding="utf-8") as f:
            f.writelines(out)
        print(f"  {t}")
    if warns:
        print(f"\n★주석에 카드·BIOS 언급 — 방마다 맞는지 손으로 봐라 ({base} 줄 번호):")
        for w in warns:
            print(f"  {w}")


if __name__ == "__main__":
    main()
