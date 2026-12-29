#!/usr/bin/env python3
"""com-host-test.py — the other end of the wire for tools/tests/device/comhost.c (DESIGN-SERIAL-LPT.md §9).

  com-host-test.py            the guest's COM1 on a pseudo-terminal of this computer: runs the machine
                              (prun, experiments/ini/ports/comhost.ini) and judges both ends
  com-host-test.py peer PATH  only the peer, on a tty / unix socket that is there already (the appliance:
                              QEMU's usb-serial or isa-serial as the host port)
"""
import os, pty, re, select, socket, subprocess, sys, termios, time, tty

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
pat = lambda n: bytes((i * 7 + (i >> 8)) & 255 for i in range(n))


class Peer:
    def __init__(self, rfd, term=None):
        self.fd, self.term, self.buf, self.bad = rfd, term, b"", 0

    def check(self, what, ok, extra=""):
        print(f"[peer] {what} {'PASS' if ok else 'FAIL'} {extra}", flush=True)
        self.bad += not ok

    def need(self, n, secs):
        end = time.time() + secs
        while len(self.buf) < n and time.time() < end:
            if select.select([self.fd], [], [], 0.2)[0]:
                self.buf += os.read(self.fd, 65536)
        got, self.buf = self.buf[:n], self.buf[n:]
        return got

    def send(self, b):
        while b:
            select.select([], [self.fd], [])
            b = b[os.write(self.fd, b[:1024]):]

    def quiet_a(self, secs):
        """A port the firmware talks on too: the guest's first letter is an «A» alone between two silences."""
        end = time.time() + secs
        while time.time() < end:
            if not select.select([self.fd], [], [], 0.3)[0]:
                if self.buf == b"A": return
                self.buf = b""
            else: self.buf += os.read(self.fd, 65536)

    def run(self, secs=40, firmware=False):
        if firmware: self.quiet_a(secs)
        for c in "ABCDEFZ":
            got = self.need(1, secs)
            self.check(f"phase {c}", got == c.encode(), repr(got))
            if got != c.encode(): return False
            if c in "AC": self.send(pat(4096))
            if c == "D": self.send(pat(1024))
            if c in "BE":
                t = time.time(); g = self.need(4096, 20); dt = time.time() - t
                self.check(f"phase {c} data", g == pat(4096), f"{len(g)} bytes in {dt:.2f} s")
            if c == "F" and self.term is not None:
                a = termios.tcgetattr(self.term)
                self.check("2400 baud, 2 stop bits", a[5] == termios.B2400 and bool(a[2] & termios.CSTOPB))
        return not self.bad


def main():
    if len(sys.argv) > 2 and sys.argv[1] == "peer":
        p = sys.argv[2]
        if os.path.exists(p) and not p.startswith("/dev/"):
            s = socket.socket(socket.AF_UNIX); s.connect(p); fd = s.fileno()
        else:
            fd = os.open(p, os.O_RDWR | os.O_NOCTTY); tty.setraw(fd)
        sys.exit(0 if Peer(fd).run(int(sys.argv[3]) if len(sys.argv) > 3 else 60, True) else 1)
    m, s = pty.openpty()
    tty.setraw(s)
    ini = "/tmp/osa-comhost.ini"
    src = open(f"{ROOT}/experiments/ini/ports/comhost.ini").read()
    open(ini, "w").write(src.replace("@PTY@", os.ttyname(s)))
    prun = f"{ROOT}/tools/prun.sh"
    r = subprocess.run([prun, "start", ini] + sys.argv[1:], capture_output=True, text=True)
    log = re.search(r"log=(\S+)", r.stdout)
    if not log: sys.exit(r.stdout[-800:] + r.stderr[-800:])
    ok = Peer(m, s).run()
    time.sleep(1)
    out = open(log[1], errors="replace").read()
    subprocess.run([prun, "stop"], capture_output=True)
    for l in out.splitlines():
        if "COMHOST" in l or "[COM1]" in l or "com-host]" in l: print(l)
    ok = ok and "fail=0000" in out
    print("OK" if ok else "FAILED")
    sys.exit(not ok)


main()
