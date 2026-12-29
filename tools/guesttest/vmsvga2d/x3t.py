#!/usr/bin/python3
# x3t.py — VMware SVGA II 2D 시험 (§X3): RECT_FILL · RECT_COPY (겹침 포함) · DEFINE_CURSOR · DEFINE_ALPHA_CURSOR.
# vmwgfx 를 떼고 sysfs resource0 (I/O) · resource1 (VRAM) · resource2 (FIFO) 로 장치를 직접 몬다.
# 결과는 VRAM 되읽기로 판정해 /root/x3.txt 에 쓴다.  단계마다 STEP 파일을 남기고 sleep — 그동안 바깥에서 화면을 찍는다.
import os, mmap, struct, time, sys
D = '/sys/bus/pci/devices/0000:01:00.0/'
out = open('/root/x3.txt', 'w')
def log(s):
    out.write(s + '\n'); out.flush()
io = os.open(D + 'resource0', os.O_RDWR)
def W(i, v):
    os.pwrite(io, struct.pack('<I', i), 0); os.pwrite(io, struct.pack('<I', v & 0xFFFFFFFF), 1)
def R(i):
    os.pwrite(io, struct.pack('<I', i), 0); return struct.unpack('<I', os.pread(io, 4, 1))[0]
fd2 = os.open(D + 'resource2', os.O_RDWR | os.O_SYNC)
fifo = mmap.mmap(fd2, 256 * 1024)
fd1 = os.open(D + 'resource1', os.O_RDWR | os.O_SYNC)
vram = mmap.mmap(fd1, 16 * 1024 * 1024)
def F(i, v=None):
    if v is None: return struct.unpack_from('<I', fifo, i * 4)[0]
    struct.pack_into('<I', fifo, i * 4, v & 0xFFFFFFFF)

W(0, 0x90000002)
log('id %x caps %x vram %x fifo %x' % (R(0), R(17), R(15), R(19)))
Wd, Ht = 800, 600
W(2, Wd); W(3, Ht); W(7, 32); W(1, 1)
MIN, MAX = 0x1000, R(19)
F(0, MIN); F(1, MAX); F(2, MIN); F(3, MIN)
W(20, 1)
pitch = R(12)
log('mode %dx%dx%d pitch %d' % (R(2), R(3), R(7), pitch))

def cmd(*words):
    n = F(2)
    for w in words:
        F(n // 4, w); n += 4
        if n >= MAX: n = MIN
    F(2, n)
def sync():
    W(21, 1)
    t = time.time()
    while R(22):
        if time.time() - t > 2: log('BUSY stuck'); break
    if F(3) != F(2): log('FIFO not drained: stop %x next %x' % (F(3), F(2)))
def px(x, y): return struct.unpack_from('<I', vram, y * pitch + x * 4)[0] & 0xFFFFFF
def step(name, secs=12):
    open('/root/STEP', 'w').write(name + '\n'); time.sleep(secs)

ok = True
def check(name, cond):
    global ok
    log(('PASS ' if cond else 'FAIL ') + name); ok = ok and cond

# 1. RECT_FILL: background · three overlapping rectangles
cmd(2, 0x202040, 0, 0, Wd, Ht)
cmd(2, 0xFF0000, 50, 50, 200, 150)
cmd(2, 0x00FF00, 150, 120, 200, 150)
cmd(2, 0x0000FF, 250, 190, 200, 150)
cmd(1, 0, 0, Wd, Ht)
sync()
check('fill bg', px(700, 500) == 0x202040 and px(0, 0) == 0x202040 and px(799, 599) == 0x202040)
check('fill red', px(60, 60) == 0xFF0000 and px(249, 119) == 0xFF0000)
check('fill green over red', px(160, 130) == 0x00FF00 and px(249, 199) == 0x00FF00)
check('fill blue', px(449, 339) == 0x0000FF and px(450, 339) == 0x202040)
check('fill edges', px(49, 60) == 0x202040 and px(50, 49) == 0x202040)
step('fill')

# 2. RECT_COPY: a striped source → non-overlapping copy, then overlapping copies (down-right · up-left)
for y in range(400, 480):          # stripes written by the CPU into VRAM
    row = b''.join(struct.pack('<I', ((x * 3) & 0xFF) << 16 | ((y * 5) & 0xFF) << 8 | 0x80) for x in range(500, 600))
    vram[y * pitch + 500 * 4: y * pitch + 600 * 4] = row
def snap(x, y, w, h): return [[px(x + i, y + j) for i in range(w)] for j in range(h)]
src = snap(500, 400, 100, 80)
cmd(3, 500, 400, 650, 400, 100, 80)       # copy right, no overlap
sync()
check('copy plain', snap(650, 400, 100, 80) == src)
cmd(3, 500, 400, 510, 410, 100, 80)       # overlap, dest below-right of source
sync()
check('copy overlap down-right', snap(510, 410, 100, 80) == src)
cmd(3, 650, 400, 640, 395, 100, 80)       # overlap, dest above-left of source
sync()
check('copy overlap up-left', snap(640, 395, 100, 80) == src)
cmd(1, 0, 0, Wd, Ht); sync()
step('copy')

# 3. DEFINE_CURSOR: 32x32 · AND 1 bpp · XOR 32 bpp — a white frame (AND 0), an inverting cross (AND 1, XOR white),
#    a transparent rest (AND 1, XOR 0) and a solid yellow 8x8 block in the middle (AND 0).
cw = ch = 32
andm, xorm = [], []
for y in range(ch):
    bits = 0
    for x in range(cw):
        frame = x < 2 or x >= cw - 2 or y < 2 or y >= ch - 2
        block = 12 <= x < 20 and 12 <= y < 20
        if not (frame or block): bits |= 1 << (31 - x)
    andm.append(struct.unpack('<I', struct.pack('>I', bits))[0])     # MSB-first bytes
    for x in range(cw):
        frame = x < 2 or x >= cw - 2 or y < 2 or y >= ch - 2
        block = 12 <= x < 20 and 12 <= y < 20
        cross = (x == 16 or y == 16) and not block
        xorm.append(0xFFFFFF if frame or cross else 0xFFFF00 if block else 0)
cmd(19, 1, 0, 0, cw, ch, 1, 32, *(andm + xorm))
sync()
W(24, 1); W(25, 100); W(26, 80); W(27, 1)
step('cursor-mono')
W(25, 160); W(26, 140)                         # moved onto the red/green rectangles
step('cursor-mono-moved')

# 4. DEFINE_ALPHA_CURSOR: 48x48 premultiplied — opaque white ring, half-transparent red disc, clear outside
aw = ah = 48
pixels = []
for y in range(ah):
    for x in range(aw):
        d2 = (x - 24) ** 2 + (y - 24) ** 2
        if d2 < 18 ** 2: a, r = 128, 128      # 50 % red, premultiplied
        elif d2 < 22 ** 2: a, r = 255, 255
        else: a, r = 0, 0
        g = b = (255 if 18 ** 2 <= d2 < 22 ** 2 else 0)
        pixels.append(a << 24 | r << 16 | g << 8 | b)
cmd(22, 2, 24, 24, aw, ah, *pixels)
sync()
W(25, 200); W(26, 200)
step('cursor-alpha')
W(27, 0)
step('cursor-off', 6)
log('RESULT ' + ('PASS' if ok else 'FAIL'))
open('/root/STEP', 'w').write('done\n')
