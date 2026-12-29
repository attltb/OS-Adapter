#!/usr/bin/env python3
"""tools/bm-vm.py — a PC for tools/bm-install-qemu-test.sh: QEMU + OVMF with an NVMe disk, and (or not) a USB stick; keys and
screenshots by QMP.   bm-vm.py DIR PC.img [USB.img] -- step…    step: keys «down*2 ret» · shot=NAME · wait=SECS ·
still=SECS (until the screen has not changed for 1 s, at most SECS) · off (power button, wait for the end)
SATA=img = a second disk · BPS=n = a slow NVMe disk"""
import json, os, socket, subprocess, sys, time, hashlib
a = sys.argv[1:]; k = a.index('--'); args, steps = a[:k], a[k+1:]
d, pc = args[0], args[1]; usb = args[2] if len(args) > 2 else None
os.makedirs(d, exist_ok=True); q = d + '/qmp'; V = d + '/vars'
if os.path.exists(q): os.unlink(q)
if not os.path.exists(V): open(V, 'wb').write(open('/usr/share/OVMF/OVMF_VARS_4M.fd', 'rb').read())
c = ['qemu-system-x86_64', '-enable-kvm', '-cpu', 'host', '-M', 'q35', '-m', '2560', '-smp', '2', '-display', 'none', '-vga', 'std', '-nic', 'none',
     '-serial', 'file:' + d + '/ser', '-qmp', f'unix:{q},server,nowait',
     '-drive', 'if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd', '-drive', 'if=pflash,format=raw,file=' + V,
     '-drive', f'if=none,id=pc,format=raw,file={pc},cache=unsafe,discard=unmap' + (',throttling.bps-write=' + os.environ['BPS'] if os.environ.get('BPS') else ''), '-device', 'nvme,drive=pc,serial=PCDISK' + ('' if usb else ',bootindex=1'), '-device', 'qemu-xhci']
if os.environ.get('SATA'): c += ['-drive', f"if=none,id=s,format=raw,file={os.environ['SATA']},cache=unsafe", '-device', 'ide-hd,drive=s,bus=ide.0']
if usb: c += ['-drive', f'if=none,id=u,format=raw,file={usb},cache=unsafe', '-device', 'usb-storage,drive=u,removable=on,bootindex=0']
if not usb: c = [x.replace(',bootindex=1', '') for x in c]
p = subprocess.Popen(c, stderr=open(d + '/qemu.err', 'w'))
for _ in range(100):
    try: s = socket.socket(socket.AF_UNIX); s.connect(q); break
    except OSError: time.sleep(.05)
f = s.makefile('rw')
def cmd(x, **kw):
    f.write(json.dumps({'execute': x, 'arguments': kw}) + '\n'); f.flush()
    while True:
        r = json.loads(f.readline())
        if 'return' in r or 'error' in r: return r
f.readline(); cmd('qmp_capabilities')
def shot(n): cmd('screendump', filename=os.path.abspath(f'{d}/{n}.png'), format='png'); return hashlib.md5(open(f'{d}/{n}.png', 'rb').read()).digest()
for st in steps:
    if st.startswith('shot='): shot(st[5:])
    elif st.startswith('wait='): time.sleep(float(st[5:]))
    elif st.startswith('still='):
        end = time.time() + float(st[6:]); last = None; n = 0
        while time.time() < end and n < 4:
            h = shot('.cur'); n = n + 1 if h == last else 0; last = h; time.sleep(.25)
    elif st == 'off':
        try: p.wait(40)
        except subprocess.TimeoutExpired: print('bm-vm: still on after 40 s', flush=True)
    else:
        for key in st.split():
            key, _, n = key.partition('*')
            for _ in range(int(n or 1)):
                cmd('send-key', keys=[{'type': 'qcode', 'data': x} for x in key.split('+')]); time.sleep(.12)
        time.sleep(.3)
if p.poll() is None: cmd('quit'); p.wait()
