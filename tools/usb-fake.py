#!/usr/bin/env python3
"""
usb-fake.py — a USB webcam or microphone for QEMU's `usb-redir` (§usb-iso, docs/device/DESIGN-P4-CLASS.md §3 U9a).

QEMU has no camera and its usb-audio only plays.  This speaks the usbredir protocol (usbredirproto.h) on a socket, so the
appliance sees a device with isochronous IN endpoints:

  cam  high speed · UVC 1.0 · YUY2 160x120 / 320x240 / 640x480 at 15 fps, 1024 or 3 x 1024 bytes per microframe
  mic  full speed · USB Audio 1.0 · 48 kHz 16-bit stereo capture

What it sends can be checked: a camera frame is a picture (bars, a moving block) whose last 8 bytes are its number and the
sum of everything before; the microphone gives a ramp (left = sample number, right = its complement) or, with --sine, 1 kHz.

  -chardev socket,id=cam,path=/tmp/cam.sock -device usb-redir,chardev=cam,bus=xh.0        (this side listens)
  tools/usb-fake.py cam /tmp/cam.sock &  ·  tools/usb-fake.py mic /tmp/mic.sock [--sine] [--ppm N] &
"""
import math, os, select, socket, struct, sys, time

KIND, PATH = sys.argv[1], sys.argv[2]
SINE = '--sine' in sys.argv
PPM = int(sys.argv[sys.argv.index('--ppm') + 1]) if '--ppm' in sys.argv else 0
W16 = lambda v: struct.pack('<H', v)
W32 = lambda v: struct.pack('<I', v)

def string(s): b = s.encode('utf-16le'); return bytes([len(b) + 2, 3]) + b

class Cam:
    speed, ids, dclass = 2, (0x1209, 0x0ca3), (0xEF, 2, 1)
    names = ['', 'OSA Test', 'Fake Webcam', 'CAM1']
    ep, sizes, fps = 0x81, [(160, 120), (320, 240), (640, 480)], 15
    def __init__(s):
        s.probe = s.block(1); s.n = s.pos = s.fid = 0; s.frame = b''; s.sent = 0
    def block(s, i):
        w, h = s.sizes[i - 1]
        return struct.pack('<HBBIHHHHHII', 1, 1, i, 10000000 // s.fps, 0, 0, 0, 0, 0, w * h * 2, 1024 if i == 1 else 3072)
    def config(s):
        vc = bytes([18, 0x24, 2, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0]) + bytes([11, 0x24, 5, 3, 1, 0, 0, 2, 0, 0, 0]) \
           + bytes([9, 0x24, 3, 2, 1, 1, 0, 3, 0])
        vc = bytes([13, 0x24, 1, 0, 1]) + W16(13 + len(vc)) + W32(6000000) + bytes([1, 1]) + vc
        f = bytes([27, 0x24, 4, 1, len(s.sizes)]) + b'YUY2\0\0\x10\0\x80\0\0\xaa\0\x38\x9b\x71' + bytes([16, 1, 0, 0, 0, 0])
        for i, (w, h) in enumerate(s.sizes):
            r = w * h * 16 * s.fps
            f += bytes([30, 0x24, 5, i + 1, 0]) + W16(w) + W16(h) + W32(r) + W32(r) + W32(w * h * 2) + W32(10000000 // s.fps) + b'\1' + W32(10000000 // s.fps)
        f += bytes([6, 0x24, 13, 1, 1, 4])
        vs = bytes([14, 0x24, 1, 1]) + W16(14 + len(f)) + bytes([s.ep, 0, 2, 0, 0, 0, 1, 0]) + f
        alt = lambda a, m: bytes([9, 4, 1, a, 1, 14, 2, 0, 0, 7, 5, s.ep, 5]) + W16(m) + b'\1'
        b = bytes([8, 11, 0, 2, 14, 3, 0, 0, 9, 4, 0, 0, 0, 14, 1, 0, 0]) + vc + bytes([9, 4, 1, 0, 0, 14, 2, 0, 0]) + vs + alt(1, 1024) + alt(2, 0x1400)
        return bytes([9, 2]) + W16(9 + len(b)) + bytes([2, 1, 0, 0x80, 250]) + b
    ifs = [(0, 14, 1, 0), (1, 14, 2, 0)]
    def mps(s, alt): return {1: 1024, 2: 3072}.get(alt, 0)
    def control(s, rt, rq, val, idx, data, n):
        if rt == 0x21 and rq == 1:
            if data[3] < 1 or data[3] > len(s.sizes): return None
            s.probe = s.block(data[3]); return b''
        if rt == 0xA1 and rq in (0x81, 0x82, 0x83, 0x87): return s.probe
        if rt == 0xA1 and rq == 0x85: return W16(26)
        if rt == 0xA1 and rq == 0x86: return b'\3'
        return None
    def next_frame(s):
        w, h = s.sizes[s.probe[3] - 1]
        bars = b''.join(bytes([y, u, y, v]) for y, u, v in
                        [(235, 128, 128), (210, 16, 146), (170, 166, 16), (145, 54, 34), (106, 202, 222), (81, 90, 240), (41, 240, 110), (16, 128, 128)]
                        for _ in range(w // 16))
        line = bytearray(bars.ljust(w * 2, b'\x10'))
        x = (s.n * 4 % (w - 16)) & ~1
        block = bytearray(line); block[x * 2:x * 2 + 32] = b'\xeb\x80' * 16
        f = bytearray(bytes(line) * (h // 2) + bytes(block) * 16 + bytes(line) * (h - h // 2 - 16))
        f[-8:-4] = W32(s.n); f[-4:] = W32(sum(f[:-4]) & 0xFFFFFFFF)
        s.n += 1; s.fid ^= 1; s.pos = 0; s.frame = bytes(f)
    def start(s): s.frame = b''; s.n = 0; s.t0 = None
    def packets(s, now, t0, sent, mps):
        """what the microframes up to now carry"""
        want = int((now - t0) * 8000 * (1 + PPM / 1e6)) - sent
        for k in range(min(want, 400)):
            if s.pos >= len(s.frame):
                if s.n > (sent + k) / 8000 * s.fps: yield b''; continue
                s.next_frame()
            d = s.frame[s.pos:s.pos + mps - 2]; s.pos += len(d)
            yield bytes([2, 0x80 | s.fid | (2 if s.pos >= len(s.frame) else 0)]) + d
    rate = 8000

class Mic:
    speed, ids, dclass = 1, (0x1209, 0x0a1c), (0, 0, 0)
    names = ['', 'OSA Test', 'Fake Microphone', 'MIC1']
    ep, rate = 0x82, 1000
    ifs = [(0, 1, 1, 0), (1, 1, 2, 0)]
    def config(s):
        ac = bytes([12, 0x24, 2, 1, 1, 2, 0, 2, 3, 0, 0, 0]) + bytes([9, 0x24, 3, 2, 1, 1, 0, 1, 0])
        ac = bytes([9, 0x24, 1, 0, 1]) + W16(9 + len(ac)) + bytes([1, 1]) + ac
        b = bytes([9, 4, 0, 0, 0, 1, 1, 0, 0]) + ac + bytes([9, 4, 1, 0, 0, 1, 2, 0, 0, 9, 4, 1, 1, 1, 1, 2, 0, 0]) \
          + bytes([7, 0x24, 1, 2, 1, 1, 0]) + bytes([11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xBB, 0]) \
          + bytes([9, 5, s.ep, 5, 196, 0, 1, 0, 0]) + bytes([7, 0x25, 1, 1, 0, 0, 0])
        return bytes([9, 2]) + W16(9 + len(b)) + bytes([2, 1, 0, 0x80, 50]) + b
    def mps(s, alt): return 196 if alt else 0
    def control(s, rt, rq, val, idx, data, n):
        if rt == 0x22: return b''
        if rt == 0xA2: return b'\x80\xBB\0'
        return None
    def start(s): s.i = 0
    def packets(s, now, t0, sent, mps):
        for _ in range(min(int((now - t0) * 1000) - sent, 100)):
            sent += 1
            n = int(sent * 48 * (1 + PPM / 1e6)) - s.i                    # an asynchronous source: its own crystal
            out = bytearray()
            for _ in range(n):
                if SINE: v = int(12000 * math.sin(2 * math.pi * s.i / 48)); out += struct.pack('<hh', v, v)
                else: out += struct.pack('<HH', s.i & 0xFFFF, ~s.i & 0xFFFF)
                s.i += 1
            yield bytes(out)

D = {'cam': Cam, 'mic': Mic}[KIND]()

def serve(c):
    c.setblocking(True)
    buf = b''; ids64 = False; cfg = 1; alt = 0; stream = None; sent = 0; dropped = 0
    def send(t, i, body): c.sendall(struct.pack('<IIQ' if ids64 else '<III', t, len(body), i) + body)
    caps = 1 << 1 | 1 << 4 | 1 << 5 | 1 << 6            # QEMU wants all of these on an xHCI
    c.sendall(struct.pack('<III', 0, 68, 0) + b'usb-fake'.ljust(64, b'\0') + W32(caps))
    def ep_info():
        ty, iv, ifn, mp = [255] * 32, [0] * 32, [0] * 32, [0] * 32
        ty[0] = ty[16] = 0; mp[0] = mp[16] = 64
        if D.mps(alt): k = 16 + (D.ep & 15); ty[k] = 1; iv[k] = 1; ifn[k] = 1; mp[k] = {3072: 0x1400}.get(D.mps(alt), D.mps(alt))
        send(5, 0, bytes(ty) + bytes(iv) + bytes(ifn) + struct.pack('<32H', *mp))
    hello = False
    while True:
        r, _, _ = select.select([c], [], [], .001 if stream else None)
        if r:
            d = c.recv(65536)
            if not d: return
            buf += d
        while True:
            h = 16 if ids64 else 12
            if len(buf) < h: break
            t, n = struct.unpack_from('<II', buf); i = struct.unpack_from('<Q' if ids64 else '<I', buf, 8)[0]
            if len(buf) < h + n: break
            b = buf[h:h + n]; buf = buf[h + n:]
            if t == 0:
                ids64 = len(b) >= 68 and bool(struct.unpack_from('<I', b, 64)[0] >> 5 & 1)
                f = [list(x) + [0] * (32 - len(D.ifs)) for x in zip(*D.ifs)]
                send(4, 0, W32(len(D.ifs)) + b''.join(bytes(x) for x in f))
                ep_info()
                send(1, 0, bytes([D.speed, *D.dclass]) + W16(D.ids[0]) + W16(D.ids[1]) + W16(0x100))
            elif t == 3: stream = None; alt = 0
            elif t == 6: cfg = b[0]; alt = 0; stream = None; ep_info(); send(8, i, bytes([0, cfg]))
            elif t == 7: send(8, i, bytes([0, cfg]))
            elif t == 9:
                if b[0] == 1: alt = b[1]; stream = None
                ep_info(); send(11, i, bytes([0, b[0], b[1]]))
            elif t == 10: send(11, i, bytes([0, b[0], alt if b[0] == 1 else 0]))
            elif t == 12:
                D.start(); stream = time.monotonic(); sent = 0
                print(f'{KIND}: stream on, alt {alt}', flush=True); send(14, i, bytes([0, b[0]]))
            elif t == 13:
                if stream: print(f'{KIND}: stream off after {sent} packets', flush=True)
                stream = None; send(14, i, bytes([0, b[0]]))
            elif t == 100:
                ep, rq, rt, _, val, idx, ln = struct.unpack_from('<BBBBHHH', b); data = b[10:]; a = None
                if (rt, rq) == (0x80, 6):
                    k = val >> 8
                    if k == 1: a = bytes([18, 1, 0, 2, *D.dclass, 64]) + W16(D.ids[0]) + W16(D.ids[1]) + bytes([0, 1, 1, 2, 3, 1])
                    elif k == 2: a = D.config()
                    elif k == 3: a = b'\4\3\t\4' if not val & 255 else string(D.names[val & 255]) if val & 255 < len(D.names) else None
                    elif k == 6 and D.speed == 2: a = bytes([10, 6, 0, 2, *D.dclass, 64, 1, 0])
                elif rt == 0x80 and rq == 0: a = b'\0\0'
                elif rt & 0x60: a = D.control(rt, rq, val, idx, data, ln)
                elif not rt & 0x80: a = b''
                st = 0 if a is not None else 4
                a = (a or b'')[:ln] if rt & 0x80 else b''
                send(100, i, struct.pack('<BBBBHHH', ep, rq, rt, st, val, idx, len(a) if rt & 0x80 else ln if not st else 0) + a)
        if stream:
            for p in D.packets(time.monotonic(), stream, sent, D.mps(alt)):
                send(102, sent & 0xFFFFFFFF, struct.pack('<BBH', D.ep, 0, len(p)) + p); sent += 1

if os.path.exists(PATH): os.unlink(PATH)
l = socket.socket(socket.AF_UNIX); l.bind(PATH); l.listen(1)
while True:
    c, _ = l.accept()
    try: serve(c)
    except (ConnectionError, BrokenPipeError): pass
    print(f'{KIND}: gone', flush=True)
