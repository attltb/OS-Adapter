#!/usr/bin/env python3
"""net-echo.py — UDP echo server for the NE2000 sustained-traffic scenario.

NE2000 실트래픽 시험의 «통제 오리진» 쪽 절반이다.  SLIRP 는
가상 게이트웨이 10.0.2.2 를 호스트의 **루프백**으로 옮기므로, 게스트가
10.0.2.2:PORT 로 보낸 UDP 는 여기 127.0.0.1:PORT 에 도착한다.  받은 그대로
돌려보내는 것이 전부다 — 판정은 게스트 쪽(ne2klive.c)이 한다.

  python3 tools/net-echo.py [port] [--quiet]

★이게 안 떠 있으면 게스트는 「응답 0」을 보고, 그건 장치 결함과 구별이 안 된다
  ([[feedback_a_missing_medium_looks_like_a_device_defect]]).  ne2klive 는 그
  경우를 위해 「호스트 에코 서버부터 확인하라」는 줄을 따로 찍는다.
"""
import socket, sys, time

port = 8099
quiet = False
for a in sys.argv[1:]:
    if a == "--quiet":
        quiet = True
    else:
        port = int(a)

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
s.bind(("127.0.0.1", port))
print(f"[net-echo] udp 127.0.0.1:{port} (guest reaches it as 10.0.2.2:{port})",
      flush=True)

n = 0
nbytes = 0
t0 = time.time()
last = t0
while True:
    data, addr = s.recvfrom(65535)
    s.sendto(data, addr)
    n += 1
    nbytes += len(data)
    if not quiet:
        now = time.time()
        if now - last >= 2.0:
            last = now
            print(f"[net-echo] {n} datagrams, {nbytes} bytes, {now - t0:.1f}s",
                  flush=True)
