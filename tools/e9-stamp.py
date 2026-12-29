#!/usr/bin/env python3
"""e9-stamp.py <unix 소켓> <출력 로그> — QEMU 의 0xE9 debugcon (chardev 소켓) 을 읽어 로그로 쓰고,
[BMARK] 줄이 끝나는 순간 다음 줄에 «[bmark-t] host <µs> us» 를 붙인다.

우리 VMM 은 BMARK 줄 끝에서 호스트 시각을 직접 찍는다 (guest_debug_port.c §bmark-t).  QEMU 축은 예전에
로그 파일을 0.5 s 마다 훑어 도착 시각을 잡아서 짧은 판 (dhry · whet 2–3 s) 의 벽시계가 수백 ms 어긋났다 —
같은 방식 (줄이 도착한 순간의 호스트 시각) 으로 맞춘다 (12-09).  시각 = CLOCK_MONOTONIC (차이만 쓴다)."""
import socket, sys, time
path, out = sys.argv[1], sys.argv[2]
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
for _ in range(200):
    try: s.connect(path); break
    except OSError: time.sleep(0.02)
else: sys.exit("e9-stamp: 소켓에 못 붙음")
buf = b""
with open(out, "ab", buffering=0) as f:
    while True:
        d = s.recv(4096)
        if not d: break
        t = time.monotonic_ns() // 1000
        f.write(d); buf += d
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            if b"[BMARK]" in line: f.write(b"[bmark-t] host %d us\n" % t)
