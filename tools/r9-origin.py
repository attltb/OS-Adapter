#!/usr/bin/env python3
"""r9-origin.py — the controlled HTTP origin for the R9 rung (NE2000 sustained).

★판정선을 「IE 로 실제 사이트」에 두지 마라:
2026년 웹은 사실상 전부 TLS 이고 1996년 브라우저의 TLS 는 죽었다.  대신 **우리가
내용을 아는 오리진**을 dev-box 에 세우고, 게스트가 가져간 바이트를 원본과 대조한다
([[feedback_absolute_ground_truth_beats_oracle_diff]] — 판정은 오라클 대조가 아니라
게스트 밖에서 계산되는 절대 기준으로).

★**반드시 prun 축에서** — SLiRP 은 게이트웨이 10.0.2.2 를 «VMM 프로세스가 사는
호스트» 의 루프백으로 옮긴다.  prun 이면 그게 dev-box(여기)이고, qrun 이면 어플라이언스
VM 안이라 여기 띄운 서버에 안 닿는다.

    tools/r9-origin.py serve            # 자산 생성 + :8000 서빙 (Ctrl-C 로 정지)
    tools/r9-origin.py gen  [dir]       # 자산만 생성

게스트에서 (Win95 + IE 3, 시작 > 실행 또는 IE 의 Ctrl+O):

    http://10.0.2.2:8000/               index    — 2칸(페이지 로드) 판정용
    http://10.0.2.2:8000/sustain.html   2.3 MB   — 큰 JPEG 12장
    http://10.0.2.2:8000/bulk.html      4.0 MB   — GIF 40장(연결 40개 = IRQ 버스트)

판정은 화면이 아니라 **pcap** 으로 한다(화면은 확인용):

    tools/prun.sh start <ini> NET_PCAP=/tmp/r9.pcap DBG_CLASSES=NET
    tools/pcap-http-verify.py /tmp/r9.pcap --www <자산 dir>

자산은 결정적이다(고정 시드) — 같은 인자면 같은 바이트가 나오므로 노트가 «자산 파일»
말고 **이 레시피**를 가리키면 된다 ([[feedback_repro_asset_reference_policy]]).
"""
import os
import random
import sys

# 노이즈를 넣는 이유: 단색 이미지는 JPEG/GIF 가 몇 KB 로 압축해 버려서 «수 MB 지속»
# 이 안 된다.  전선에 실제 바이트가 흘러야 링 랩어라운드와 IRQ 버스트가 생긴다.
JPEG_COLORS = [(200, 30, 30), (30, 140, 60), (40, 60, 190), (220, 160, 20),
               (120, 40, 160), (20, 160, 170), (180, 90, 30), (90, 90, 90),
               (210, 60, 140), (60, 120, 20), (30, 30, 30), (200, 200, 40)]
N_GIF = 40


def gen(www):
    from PIL import Image, ImageDraw
    os.makedirs(www, exist_ok=True)
    total = 0

    open(os.path.join(www, "index.html"), "w").write(
        '<html><head><title>OSA R9 origin</title></head>\n'
        '<body bgcolor="#ffffff">\n<h1>OSA R9 CONTROLLED ORIGIN</h1>\n'
        "<p>If you can read this in Internet Explorer, rung 2 (page load over "
        "NE2000) is on the wire.</p>\n<p>MARKER-R9-INDEX-OK</p>\n<ul>\n"
        '<li><a href="/sustain.html">sustain.html (12 big JPEGs)</a></li>\n'
        '<li><a href="/bulk.html">bulk.html (40 GIFs)</a></li>\n'
        "</ul>\n</body></html>\n")

    # ── sustain.html — 큰 자산 소수.  한 연결에 오래 흐르는 스트림. ──────────
    for i, c in enumerate(JPEG_COLORS):
        im = Image.new("RGB", (800, 600), c)
        px = im.load()
        rnd = random.Random(1000 + i)
        for y in range(600):
            for x in range(0, 800, 2):
                v = rnd.randint(0, 60)
                px[x, y] = (min(255, c[0] + v), min(255, c[1] + v), min(255, c[2] + v))
        d = ImageDraw.Draw(im)
        d.rectangle([20, 20, 780, 120], fill=(255, 255, 255))
        d.text((40, 60), "IMAGE %02d  OSA-R9-SUSTAIN" % i, fill=(0, 0, 0))
        im.save(os.path.join(www, "img%02d.jpg" % i), quality=92)
        total += os.path.getsize(os.path.join(www, "img%02d.jpg" % i))
    h = ['<html><head><title>OSA R9 sustained</title></head><body bgcolor="#ffffff">',
         "<h1>OSA R9 SUSTAINED LOAD</h1><p>MARKER-R9-SUSTAIN-TOP</p>"]
    for i in range(len(JPEG_COLORS)):
        h.append('<p>IMG %02d</p><img src="img%02d.jpg" width="800" height="600">' % (i, i))
    h.append("<p>MARKER-R9-SUSTAIN-BOTTOM</p></body></html>")
    open(os.path.join(www, "sustain.html"), "w").write("\n".join(h))

    # ── bulk.html — 작은 자산 다수.  연결 churn 과 IRQ 버스트 쪽을 태운다. ───
    for i in range(N_GIF):
        rnd = random.Random(5000 + i)
        im = Image.new("P", (320, 240))
        pal = []
        for k in range(256):
            pal += [(k * 7 + i * 13) % 256, (k * 11 + i * 29) % 256, (k * 3 + i * 5) % 256]
        im.putpalette(pal)
        im.putdata([rnd.randint(0, 255) for _ in range(320 * 240)])
        im.save(os.path.join(www, "g%02d.gif" % i))
        total += os.path.getsize(os.path.join(www, "g%02d.gif" % i))
    h = ['<html><head><title>OSA R9 bulk</title></head><body bgcolor="#ffffff">',
         "<h1>OSA R9 BULK LOAD</h1><p>MARKER-R9-BULK-TOP</p>"]
    for i in range(N_GIF):
        h.append('<img src="g%02d.gif" width="80" height="60">' % i)
    h.append("<p>MARKER-R9-BULK-BOTTOM</p></body></html>")
    open(os.path.join(www, "bulk.html"), "w").write("\n".join(h))

    print("[r9-origin] %s — %.2f MB of assets" % (www, total / 1048576.0))
    return www


def main():
    args = sys.argv[1:]
    cmd = args[0] if args else "serve"
    www = args[1] if len(args) > 1 else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "build", "r9-www")
    www = os.path.abspath(www)
    if cmd not in ("gen", "serve"):
        print(__doc__)
        return 2
    gen(www)
    if cmd == "gen":
        return 0
    import http.server
    import socketserver
    os.chdir(www)
    # 게스트에서 본 주소는 10.0.2.2:8000 (SLiRP 게이트웨이 = 이 호스트의 루프백).
    with socketserver.TCPServer(("0.0.0.0", 8000),
                                http.server.SimpleHTTPRequestHandler) as srv:
        print("[r9-origin] serving %s on :8000 — guest sees http://10.0.2.2:8000/" % www)
        srv.serve_forever()


if __name__ == "__main__":
    sys.exit(main() or 0)
