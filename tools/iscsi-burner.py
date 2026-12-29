#!/usr/bin/env python3
"""tools/iscsi-burner.py — the software CD/DVD writer (src/host/optical_sim.c) as an iSCSI drive: another OS sees a real
burning drive.  For the Windows box's §cd-pass (win/optical_dev_win.c) in tools/win10-vm.sh.

  tools/iscsi-burner.py cdrw:/tmp/disc.img [port 3260]        OSIM_* knobs as in optical_sim.c · listens on 127.0.0.1

In the Windows VM (QEMU user network: the host is 10.0.2.2), PowerShell as administrator:
  Start-Service MSiSCSI; New-IscsiTargetPortal 10.0.2.2; Connect-IscsiTarget iqn.2026-12.osa:burner
QEMU: -usb -device usb-bot,id=ub -drive file=iscsi://127.0.0.1/iqn.2026-12.osa:burner/0,if=none,id=w,format=raw
      -device scsi-generic,drive=w,bus=ub.0,lun=0          (no -snapshot)      BURNER_LOG=1 prints every command.
One session, one LUN, no digests; writes go through R2T (InitialR2T=Yes · ImmediateData=No).
"""
import ctypes, os, shutil, socket, struct, subprocess, sys, tempfile, threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
IQN = "iqn.2026-12.osa:burner"
MAXD = 262144

class Res(ctypes.Structure):
    _fields_ = [("sense", ctypes.c_uint8 * 32), ("nsense", ctypes.c_uint8), ("got", ctypes.c_uint32)]

def load():
    d = tempfile.mkdtemp(prefix="osa-burner-")
    open(d + "/stub.c", "w").write(
        "#include <stdio.h>\n#include <stdint.h>\nvoid serial_print(const char *s){fputs(s,stderr);}\n"
        "void serial_printf(const char *f, ...){(void)f;}\n")
    inc = [f"-I{ROOT}/src", f"-I{ROOT}/src/host/shim"]
    subprocess.check_call(["gcc", "-O2", "-shared", "-fPIC", "-w", *inc, "-o", d + "/sim.so", ROOT + "/src/host/optical_sim.c", d + "/stub.c"])
    lib = ctypes.CDLL(d + "/sim.so"); shutil.rmtree(d)
    return lib

def rd(s, n):
    b = b""
    while len(b) < n:
        x = s.recv(n - len(b))
        if not x: raise EOFError
        b += x
    return b

def pdu_in(s):
    h = rd(s, 48); n = int.from_bytes(h[5:8], "big"); rd(s, h[4] * 4)
    d = rd(s, (n + 3) & ~3)[:n]
    return h, d

class Conn:
    def __init__(c, s, sim): c.s, c.sim, c.stat, c.exp, c.maxd, c.ttt = s, sim, 1, 0, 8192, 0

    def out(c, op, flags, itt, data=b"", b2=0, b3=0, lun=bytes(8), w20=0xFFFFFFFF, status=True, tail=bytes(12)):
        sn = c.stat
        if status: c.stat = (c.stat + 1) & 0xFFFFFFFF
        h = struct.pack(">BBBB", op, flags, b2, b3) + b"\0" + len(data).to_bytes(3, "big") + lun + itt + \
            struct.pack(">IIII", w20, sn, c.exp, (c.exp + 32) & 0xFFFFFFFF) + tail
        c.s.sendall(h + data + bytes(-len(data) % 4))

    def cmdsn(c, h):
        if not h[0] & 0x40: c.exp = (struct.unpack(">I", h[24:28])[0] + 1) & 0xFFFFFFFF

    def negotiate(c, d):
        r = []
        for kv in d.split(b"\0"):
            if b"=" not in kv: continue
            k, v = kv.decode().split("=", 1)
            if k == "MaxRecvDataSegmentLength": c.maxd = int(v, 0); r.append(f"{k}={MAXD}")
            elif k in ("HeaderDigest", "DataDigest", "AuthMethod"): r.append(k + "=None")
            elif k in ("ImmediateData", "IFMarker", "OFMarker"): r.append(k + "=No")
            elif k in ("InitialR2T", "DataPDUInOrder", "DataSequenceInOrder"): r.append(k + "=Yes")
            elif k in ("MaxConnections", "MaxOutstandingR2T"): r.append(k + "=1")
            elif k in ("ErrorRecoveryLevel", "DefaultTime2Retain"): r.append(k + "=0")
            elif k == "DefaultTime2Wait": r.append(k + "=2")
            elif k in ("MaxBurstLength", "FirstBurstLength"): r.append(f"{k}={min(int(v, 0), MAXD)}")
            elif k == "SendTargets": r += ["TargetName=" + IQN, "TargetAddress=10.0.2.2:%d,1" % c.port]
        return r

    def login(c, h, d):
        c.exp = struct.unpack(">I", h[24:28])[0]                 # login is immediate: CmdSN does not move
        r = c.negotiate(d); f = h[1]
        if not c.logged: r.append("TargetPortalGroupTag=1"); c.logged = True
        body = "".join(x + "\0" for x in r).encode()
        sn = c.stat; c.stat += 1
        tsih = h[14:16] if h[14:16] != b"\0\0" else (b"\0\1" if f & 0x83 == 0x83 else b"\0\0")
        c.s.sendall(bytes([0x23, f, 0, 0, 0]) + len(body).to_bytes(3, "big") + h[8:14] + tsih + h[16:20] + bytes(4) +
                    struct.pack(">III", sn, c.exp, c.exp + 32) + bytes(12) + body + bytes(-len(body) % 4))

    def scsi(c, h, d):
        itt, lun, cdb, want = h[16:20], h[8:16], h[32:48], struct.unpack(">I", h[20:24])[0]
        rdf, wrf = h[1] & 0x40, h[1] & 0x20
        data, sense, status = b"", b"", 0
        if wrf and want:
            d, off, n = bytearray(d), len(d), 0
            while off < want:
                m = min(want - off, MAXD); c.ttt += 1
                c.out(0x31, 0x80, itt, lun=lun, w20=c.ttt, status=False, tail=struct.pack(">III", n, off, m)); n += 1
                got = 0
                while got < m:
                    h2, d2 = pdu_in(c.s)
                    if h2[0] & 0x3F != 5: raise ValueError("a PDU inside a write: %02x" % h2[0])
                    d += d2; got += len(d2)
                off += m
        op = cdb[0]
        if lun[1] and op != 0xA0: status, sense = 2, bytes([0x70, 0, 5, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x25, 0, 0, 0, 0, 0])
        elif op == 0xA0: data = struct.pack(">II", 8, 0) + bytes(8)
        elif op == 0x12 and cdb[1] & 1:
            pg = {0: b"\0\x80\x83", 0x80: b"OSABURN1", 0x83: b"\x02\1\0\x08OSABURN1"}.get(cdb[2])
            if pg is None: status, sense = 2, bytes([0x70, 0, 5, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x24, 0, 0, 0, 0, 0])
            else: data = bytes([5, cdb[2], 0, len(pg)]) + pg
        else:
            buf = (ctypes.c_uint8 * max(want, 4096))(*(d if wrf else b""))
            res = Res()
            e = c.sim.osim_cmd((ctypes.c_uint8 * 16)(*cdb), 2 if wrf else 1 if rdf else 0, buf, want, ctypes.byref(res))
            if e: status, sense = 2, bytes(res.sense[:18])
            elif rdf: data = bytes(buf[:min(res.got, want)])
        if os.environ.get("BURNER_LOG"):
            print(cdb[:12].hex(), "want", want, "got", len(data), "st", status, sense[2:3].hex(), sense[12:14].hex(), file=sys.stderr, flush=True)
        n = 0
        for o in range(0, len(data), c.maxd):
            p = data[o:o + c.maxd]
            c.out(0x25, 0x80 if o + len(p) == len(data) else 0, itt, p, lun=lun, status=False, tail=struct.pack(">III", n, o, 0)); n += 1
        left = want - len(data) if rdf and not status else 0
        body = struct.pack(">H", len(sense)) + sense if sense else b""
        c.out(0x21, 0x80 | (2 if left else 0), itt, body, b3=status, w20=0, tail=struct.pack(">III", n, 0, left))

    def run(c):
        c.logged = False
        while True:
            h, d = pdu_in(c.s); op = h[0] & 0x3F
            if op != 5 and op != 3: c.cmdsn(h)
            if op == 3: c.login(h, d)
            elif op == 1: c.scsi(h, d)
            elif op == 0:
                if h[16:20] != b"\xff" * 4: c.out(0x20, 0x80, h[16:20], d)
            elif op == 4: c.out(0x24, 0x80, h[16:20], "".join(x + "\0" for x in c.negotiate(d)).encode())
            elif op == 2: c.out(0x22, 0x80, h[16:20], w20=0)
            elif op == 6: c.out(0x26, 0x80, h[16:20], w20=0); return
            else: print("PDU %02x ignored" % op, file=sys.stderr)

def main():
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 3260
    sim = load(); sim.osim_cmd.restype = ctypes.c_uint32
    if sim.osim_open(b"sim:" + sys.argv[1].encode()) < 0: sys.exit("cannot open " + sys.argv[1])
    l = socket.socket(); l.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); l.bind(("127.0.0.1", port)); l.listen(4)
    def one(s):
        c = Conn(s, sim); c.port = port
        try: c.run()
        except (EOFError, OSError): pass
    print("ready", flush=True)
    while True:
        s, _ = l.accept(); s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        threading.Thread(target=one, args=(s,), daemon=True).start()
main()
