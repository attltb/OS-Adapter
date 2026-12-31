#!/usr/bin/env python3
"""tools/seat-vm.py — a bare-metal PC in QEMU to try things on, left running between calls (§multi · tools/seat-check.sh).
Our kernel and initramfs are started directly (no firmware, no GRUB), the install volume is a disk image.
  seat-vm.py start DIR IMG [append…]     GL=1 = a GPU with 3D · HEADS=2 = two monitors (shot2=NAME = the second one's picture; append video=Virtual-2:1280x800e) · MEM=MB · SMP=n · SCSI=img = one more disk · NET=user,model=e1000 = a network · QA=none|pa|wav (DIR/snd.wav)
  seat-vm.py DIR step…    keys «down*2 ret ctrl+alt+home» · wait=SECS · shot=NAME · grep=REGEX[@N] (until the log has it N times; 40 s)
                          · mouse=dx,dy · click · plug=NAME,IMG · pull=NAME (a USB stick; IMG = usb-ccid …: that device, NAME = x…) · sh=CMD (in the PC) · power (the button) · end (until the PC is off; 60 s) · quit
Files in DIR: ser (the log) · NAME.png"""
import json, os, re, socket, struct, subprocess, sys, time
def shell_initrd(d, base):
    """the initramfs + a shell on a virtio port (step «sh=CMD»), so a test can end a program or look around — nothing of it in the product"""
    def ent(name, data, mode, n):
        name = name.encode() + b'\0'
        h = b'070701' + b''.join(b'%08x' % v for v in (n, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name), 0)) + name
        return h + b'\0' * (-len(h) % 4) + data + b'\0' * (-len(data) % 4)
    wrap = b"""#!/bin/busybox sh
/bin/busybox mknod /dev/null c 1 3
( export PATH=/bin:/usr/bin; B=/bin/busybox; while :; do for p in /dev/vport*p1; do [ -c "$p" ] && $B sh <> "$p" >&0 2>&1; done; $B usleep 200000; done ) &
exec /init.real "$@"
"""
    tool = b"""#!/bin/busybox sh
# t usb (the machines that have a USB device, NAME:disk, NAME:dev) - t pid NAME - t front (whose screen it is) - t kill NAME - t up (the machines and the Manager that run)
n() { m=$(/bin/busybox tr '\\0' '\\n' < /proc/$1/environ 2>/dev/null | /bin/busybox sed -n 's/^META_MOUNT=//p'); case "$m" in */manager) echo Manager;; /meta) /bin/busybox tr '\\0' '\\n' < /proc/$1/environ | /bin/busybox sed -n 's/^OSA_MACHINE=//p' | /bin/busybox grep . || echo Manager;; '') /bin/busybox grep -q . /proc/$1/environ 2>/dev/null && echo Manager;; *) echo ${m##*/};; esac; }
all() { for p in $(/bin/busybox pidof kvm-vmm-drm exe | /bin/busybox tr ' ' '\\n' | /bin/busybox sort -un); do /bin/busybox grep -q osa-seat /proc/$p/comm || { m=$(n $p); [ -n "$m" ] && echo $p $m; }; done; }   # (one that just ended has no name)
case $1 in usb) all | while read p m; do ls -l /proc/$p/fd 2>/dev/null | /bin/busybox grep -q /dev/bus/usb/ && echo -n "$m:dev "
  /bin/busybox tr -c '\\40-\\176' '\\n' < /run/os-adapter/running | /bin/busybox grep '^/host/*machines/\\|^/dev/sd' | /bin/busybox grep -x -A1 "/host/*machines/$m" | /bin/busybox grep -q ^/dev && echo -n "$m:disk "; done; echo;; pid) all | while read p m; do [ "$m" = "$2" ] && echo $p; done;; kill) kill -9 $($0 pid $2);; up) all | while read p m; do echo -n "$m "; done; echo;;
front) n $(/bin/busybox od -An -tu4 -j8 -N4 /run/os-adapter/running);; esac
"""
    ov = ent('bin/t', tool, 0o100755, 3) + ent('init.real', open('appliance/appliance-init', 'rb').read(), 0o100755, 1) + ent('init', wrap, 0o100755, 2) + ent('TRAILER!!!', b'', 0, 0)
    b = open(base, 'rb').read(); open(d + '/initrd', 'wb').write(b + b'\0' * (-len(b) % 512) + ov)
    return d + '/initrd'
def start(d, img, *app):
    os.makedirs(d, exist_ok=True); q = d + '/qmp'
    for x in (q, d + '/ser', d + '/sh'):
        if os.path.exists(x): os.unlink(x)
    j = json.loads(subprocess.run(['sfdisk', '-J', img], capture_output=True, text=True, check=True).stdout)['partitiontable']['partitions'][-1]
    uu = subprocess.run(['blkid', '-p', '-O', str(j['start'] * 512), '-s', 'UUID', '-o', 'value', img], capture_output=True, text=True).stdout.strip()
    gl = os.environ.get('GL') == '1'; aud = os.environ.get('QA', 'none')
    c = ['qemu-system-x86_64', '-enable-kvm', '-cpu', 'host', '-M', 'q35', '-m', os.environ.get('MEM', '3072'), '-smp', os.environ.get('SMP', '4'),
         '-kernel', os.environ.get('KERNEL', 'build/appliance-bzImage'), '-initrd', shell_initrd(d, os.environ.get('INITRD', 'build/appliance-initramfs.gz')),
         '-append', f'console=ttyS0,115200 loglevel=4 osa.vol={uu} osa.dir=/ osaenv.POST_WARMUP_MS=0 ' + ' '.join(app),
         '-serial', 'file:' + d + '/ser', '-device', 'virtio-serial-pci', '-chardev', f'socket,id=sh,path={d}/sh,server=on,wait=off', '-device', 'virtserialport,chardev=sh,name=osa.sh', '-qmp', f'unix:{q},server,nowait', '-nic', 'none',
         '-drive', f'if=none,id=pc,format=raw,file={img},cache=unsafe,snapshot=on', '-device', 'nvme,drive=pc,serial=PCDISK',
         '-audiodev', aud + ',id=snd0' + (f',path={d}/snd.wav' if aud == 'wav' else ''), '-device', 'intel-hda', '-device', 'hda-duplex,audiodev=snd0', '-device', 'qemu-xhci', '-device', 'usb-mouse']
    if os.environ.get('HEADS') == '2': c += ['-vga', 'none', '-device', ('virtio-vga-gl' if gl else 'virtio-vga') + ',id=gpu,max_outputs=2', '-display', 'egl-headless' if gl else 'none'] + (['-vnc', f'unix:{d}/vnc'] if gl else [])
    else: c += ['-vga', 'none', '-device', 'virtio-gpu-gl-pci,id=gpu', '-display', 'egl-headless', '-vnc', f'unix:{d}/vnc'] if gl else ['-vga', 'std', '-display', 'none']
    if os.environ.get('NET'): c += ['-nic', os.environ['NET']]
    if os.environ.get('SCSI'): c += ['-drive', f"if=none,id=s,format=raw,file={os.environ['SCSI']},snapshot=on", '-device', 'ide-hd,drive=s,bus=ide.0']
    if gl: open(d + '/gl', 'w').close()
    p = subprocess.Popen(c, stdout=subprocess.DEVNULL, stderr=open(d + '/qemu.err', 'w'), start_new_session=True,
                         env=dict(os.environ, TMPDIR='/dev/shm') if os.path.isdir('/dev/shm') else None)      # snapshot=on's file (~20 MB a PC; QEMU's own place is /var/tmp)
    open(d + '/pid', 'w').write(str(p.pid)); time.sleep(.5)
    if p.poll() is not None: sys.exit(open(d + '/qemu.err').read())
def vnc_shot(d, name):
    """a GPU with 3D: QMP's screendump has no surface to read, its VNC server does (RFB 3.8, raw)"""
    from PIL import Image
    s = socket.socket(socket.AF_UNIX); s.connect(d + '/vnc'); f = s.makefile('rwb')
    def put(b): f.write(b); f.flush()
    f.read(12); put(b'RFB 003.008\n'); f.read(f.read(1)[0]); put(b'\1'); f.read(4); put(b'\1')
    w, h = struct.unpack('>HH', f.read(4)); f.read(16); f.read(struct.unpack('>I', f.read(4))[0])
    put(b'\0\0\0\0' + struct.pack('>BBBBHHHBBBxxx', 32, 24, 0, 1, 255, 255, 255, 16, 8, 0)); put(struct.pack('>BxHi', 2, 1, 0))
    put(struct.pack('>BBHHHH', 3, 0, 0, 0, w, h)); im = Image.new('RGB', (w, h)); left = w * h
    while left > 0:
        if f.read(1) != b'\0': break
        for _ in range(struct.unpack('>xH', f.read(3))[0]):
            x, y, rw, rh, _e = struct.unpack('>HHHHi', f.read(12)); left -= rw * rh
            im.paste(Image.frombytes('RGB', (rw, rh), f.read(rw * rh * 4), 'raw', 'BGRX'), (x, y))
    im.save(f'{d}/{name}.png'); s.close()
def drive(d, steps):
    s = socket.socket(socket.AF_UNIX); s.connect(d + '/qmp'); f = s.makefile('rw')
    def cmd(x, **kw):
        f.write(json.dumps({'execute': x, 'arguments': kw}) + '\n'); f.flush()
        while True:
            r = json.loads(f.readline())
            if 'return' in r: return r
            if 'error' in r: print('qmp:', r['error']['desc'], flush=True); return r
    f.readline(); cmd('qmp_capabilities'); bad = 0
    log = lambda: open(d + '/ser', 'rb').read().decode('utf-8', 'replace')
    for st in steps:
        if st.startswith('shot='):
            if os.path.exists(d + '/gl'): vnc_shot(d, st[5:])
            else: cmd('screendump', filename=os.path.abspath(f'{d}/{st[5:]}.png'), format='png')
        elif st.startswith('shot2='): cmd('screendump', filename=os.path.abspath(f'{d}/{st[6:]}.png'), format='png', device='gpu', head=1)
        elif st.startswith('wait='): time.sleep(float(st[5:]))
        elif st.startswith('grep='):
            rx, _, n = st[5:].partition('@'); t = time.time()
            while len(re.findall(rx, log())) < int(n or 1) and time.time() - t < 40: time.sleep(.1)
            if len(re.findall(rx, log())) < int(n or 1): print(f'  not in the log: {st[5:]}'); bad = 1
        elif st.startswith('mouse='):
            for ax, v in zip('xy', st[6:].split(',')): cmd('input-send-event', events=[{'type': 'rel', 'data': {'axis': ax, 'value': int(v)}}])
        elif st == 'click':
            for on in (True, False): cmd('input-send-event', events=[{'type': 'btn', 'data': {'button': 'left', 'down': on}}]); time.sleep(.1)
        elif st.startswith('sh='):                 # a command in the PC; what it prints
            for _ in range(20):                    # the PC opens the port again after each command: ask until it hears
                t = socket.socket(socket.AF_UNIX); t.connect(d + '/sh'); t.settimeout(.5); out = b''
                t.sendall(b"echo HEAR; read -r x; eval \"$x\"; echo '=E''ND='; exit\n")
                try:
                    while b'HEAR' not in out: out += t.recv(4096)
                    break
                except OSError: t.close(); time.sleep(.1)
            else: print('  no answer'); bad = 1; continue
            t.settimeout(20); t.sendall(st[3:].encode() + b'\n')
            try:
                while b'=END=' not in out: out += t.recv(4096)
            except OSError: print('  no end'); bad = 1
            out = out.replace(b'HEAR', b'')
            print(out.decode('utf-8', 'replace').replace('=END=', '').strip(), flush=True); t.close()
        elif st.startswith('plug='):              # a USB stick: plug=NAME,IMG · pull=NAME
            n, _, img = st[5:].partition(',')
            if img.startswith('usb-'): cmd('device_add', driver=img, id=n); continue
            cmd('blockdev-add', **{'driver': 'raw', 'node-name': 'd' + n, 'file': {'driver': 'file', 'filename': os.path.abspath(img), 'locking': 'off'}})
            cmd('device_add', driver='usb-storage', id=n, drive='d' + n, serial='STICK' + n)
        elif st.startswith('pull='):
            cmd('device_del', id=st[5:]); time.sleep(.5); cmd('blockdev-del', **{'node-name': 'd' + st[5:]}) if not st.startswith('pull=x') else None
        elif st == 'power': cmd('system_powerdown')
        elif st == 'quit': cmd('quit'); return bad
        elif st == 'end':
            pid = int(open(d + '/pid').read()); t = time.time()
            def lives():
                try: return open(f'/proc/{pid}/stat').read().split()[2] != 'Z'
                except OSError: return False
            while lives() and time.time() - t < 60: time.sleep(.1)
            if lives(): print('  the PC is still on'); bad = 1
            return bad
        else:
            for key in st.split():
                key, _, n = key.partition('*')
                for _ in range(int(n or 1)): cmd('send-key', keys=[{'type': 'qcode', 'data': x} for x in key.split('+')]); time.sleep(.15)
    return bad
if len(sys.argv) < 3: sys.exit(__doc__)
if sys.argv[1] == 'start': start(*sys.argv[2:])
else: sys.exit(drive(sys.argv[1], sys.argv[2:]))
