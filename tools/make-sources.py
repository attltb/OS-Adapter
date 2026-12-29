#!/usr/bin/env python3
"""tools/make-sources.py — the source code that goes up beside a release (GPL-2.0 §3 · LGPL).  Called by tools/make-release.sh.

    tools/make-sources.py --version V --payload DIR --out DIR [--rev HEAD] [--list]
    tools/make-sources.py --version V --windows SRC --out DIR      after the first: what the Windows setup.exe adds (SRC = its /DSrc)

  osa-source-V.tar.gz          OS Adapter itself, from the commit it was built from (OURS below — what the SHIP build needs; the
                               repository also holds benchmarks and period programs that are not ours to give out)
  osa-source-parts-V.tar       the parts we fetch pinned: Linux · BusyBox · GRUB · shim · OpenGLide · FreeDOS's packages · GNU FreeFont
  osa-source-ubuntu-V.tar      the source packages of every Ubuntu library and tool copied into boot/ and the initramfs
  SOURCES-V.txt                which file comes from which source · each source file's SHA-256

  osa-source-windows-V.tar · SOURCES-windows-V.txt      --windows: FFmpeg, x264, FLAC, SDL ... beside the .exe and inside it.  Its
                               payload and commit must be the release's own (the three above cover those).

Nothing is taken on trust: every file of the payload and of its initramfs must be found (byte for byte in an installed package, or
named in KNOWN), else this stops — a new part cannot ship without its source.  Ubuntu's sources come from Launchpad, which keeps
every version ever published, checked against its SHA-256.  Downloads are kept in build/source-cache (≈ 1.1 GB the first time).
--list = only the inventory, nothing fetched."""
import argparse, concurrent.futures as cf, filecmp, glob, hashlib, json, os, re, shutil, subprocess, sys, tarfile, tempfile
import time, urllib.parse, urllib.request, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)
CACHE = 'build/source-cache'
GH_MAX = 2 * 1024**3                      # a GitHub release asset must be smaller than 2 GiB

# OS Adapter's own source: enough for «make SHIP=1» (checked by tools/sources-selftest.sh)
OURS = '''LICENSE Makefile vmm.mk osa-paths.conf src third_party appliance installer keys po resources tools/dslc tools/grub
tools/glide-host tools/ffmpeg-win tools/pkg tools/kvm-harness tools/snap_layout_shim tools/win-hostinc tools/vgareg tools/virgl-win
tools/freedos-patches tools/disks/freedos-dev experiments/ini/freedos/default.ini'''.split()      # + the files right in tools/

# payload / initramfs files that are no Ubuntu package's: pattern → where the source is
KNOWN = [
    (r'boot/(VERSION|PIECES|initramfs\.gz|ASSETS/.*|EFI/SHIMX64\.CA|[A-Z]+/SOURCE\.txt|[A-Z]+/LICENSE\.\w+\.txt)$', 'OS Adapter'),
    (r'boot/PRINTER/FONTS/(courier|roman|sansserif)\.ttf$', 'freefont'),
    (r'boot/PRINTER/FONTS/', 'OS Adapter (resources/printer-fonts)'),
    (r'boot/bzImage$|initramfs/lib/modules/', 'linux'),
    (r'boot/OSAGPU\.SQF$|initramfs/lib/firmware/', 'linux-firmware (vendor firmware: binary only, its terms in WHENCE and LICENSES)'),
    (r'boot/(GRUBX64\.EFI|EFI/(BOOTX64|grubx64-sb)\.(EFI|efi))$', 'grub'),
    (r'boot/EFI/(SHIMX64|MMX64)\.EFI$', 'shim'),
    (r'boot/FREEDOS/', 'freedos'),
    (r'boot/GLIDE/libglide2x\.so$', 'openglide'),
    (r'boot/MIDI/GM\.sf3$', 'MuseScore General (MIT: no source needed)'),
    (r'initramfs/bin/busybox$', 'busybox'),
    (r'initramfs/(init|etc/.*|usr/bin/(kvm-vmm-drm|osa-install|osa-drivers|lsblk))$', 'OS Adapter'),
]
FREEDOS_ZIP = ('https://www.ibiblio.org/pub/micro/pc-stuff/freedos/files/distributions/1.4/FD14-LiveCD.zip',
               '2020ff6bb681967fd6eff8f51ad2e5cd5ab4421165948cef4246e4f7fcaf6339')       # its verify.txt
FREEFONT = ('https://ftp.gnu.org/gnu/freefont/freefont-src-20120503.tar.gz',
            '0d62e2e22655f841c3ac5fb8c8059a52fe2c09c695d9e8eda9903406e942657a')


def die(m):
    sys.exit(f'make-sources: {m}')


def run(*a, **k):
    r = subprocess.run(a, capture_output=True, **k)
    if r.returncode:
        die(f'{" ".join(a)}: {r.stderr.decode(errors="replace").strip()[-300:]}')
    return r.stdout


def sha256(p):
    with open(p, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def fetch(url, dst, sha):
    """url → dst, unless it is there already; always checked"""
    if not os.path.exists(dst):
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        for i in range(4):
            try:
                with urllib.request.urlopen(url, timeout=60) as r, open(dst + '.part', 'wb') as f:
                    shutil.copyfileobj(r, f, 1 << 20)
                break
            except OSError as e:
                if i == 3:
                    die(f'{url}: {e}')
                time.sleep(3 * (i + 1))
        os.replace(dst + '.part', dst)
    if sha256(dst) != sha:
        os.remove(dst)
        die(f'{url}: not the expected file (SHA-256)')
    return dst


# ---- what is shipped ----
def inventory(payload, ird):
    """[(name, path)] — boot/… and initramfs/…"""
    out = []
    for top, label in ((payload, 'boot'), (ird, 'initramfs')):
        for d, _, fs in os.walk(top):
            for f in fs:
                p = os.path.join(d, f)
                if not os.path.islink(p):
                    out.append((label + '/' + os.path.relpath(p, top), p))
    return sorted(out)


def installed(names):
    """file name → the installed files of that name (the packages' own lists — alternatives and links resolved later)"""
    want, at = set(names), {}
    for l in os.listdir('/var/lib/dpkg/info'):
        if l.endswith('.list') and l != 'os-adapter.list':         # (our own package, installed here, holds the same files)
            pkg = l[:-5]
            for line in open('/var/lib/dpkg/info/' + l, errors='replace'):
                p = line.rstrip('\n')
                b = p.rsplit('/', 1)[-1]
                if b in want:
                    at.setdefault(b, []).append((pkg, p))
    return at


def pkg_source(pkgs):
    r = run('dpkg-query', '-W', '-f', '${Package}:${Architecture} ${Package} ${source:Package} ${source:Version}\n', *pkgs).decode()
    m = {}
    for l in r.splitlines():
        full, short, s, v = l.split()
        m[full] = m[short] = (s, v)
    return m


def attribute(files):
    names = [os.path.basename(n) for n, _ in files]
    # a file may have been renamed or be a soname link: also look for what /usr/lib's link of that name points to
    real = {}
    for b in set(names):
        for d in ('/usr/lib/x86_64-linux-gnu/', '/usr/lib64/', '/usr/bin/'):
            if os.path.exists(d + b):
                real[b] = os.path.basename(os.path.realpath(d + b))
    real['lsblk.bin'] = 'lsblk'
    at = installed(set(names) | set(real.values()))
    owner, lost = {}, []
    for n, p in files:
        k = next((w for pat, w in KNOWN if re.match(pat, n)), None)
        if k:
            owner[n] = k
            continue
        b = os.path.basename(n)
        hit = next((pkg for x in (b, real.get(b)) if x for pkg, q in at.get(x, [])
                    if os.path.isfile(q) and filecmp.cmp(p, q, False)), None)
        if hit:
            owner[n] = ('deb', hit)
        else:
            lost.append(n)
    if lost:
        die('no source known for (★add it to KNOWN and to the sources, or do not ship it):\n  ' + '\n  '.join(lost))
    src = pkg_source(sorted({o[1] for o in owner.values() if isinstance(o, tuple)}))
    return {n: src[o[1]] if isinstance(o, tuple) else o for n, o in owner.items()}


# ---- Ubuntu source packages ----
LP = 'https://api.launchpad.net/1.0/ubuntu/+archive/primary'


def lp(url):
    for i in range(4):
        try:
            return json.load(urllib.request.urlopen(url, timeout=60))
        except (OSError, ValueError) as e:
            if i == 3:
                die(f'{url}: {e}')
            time.sleep(3 * (i + 1))


def ubuntu(sv):
    s, v = sv
    d = f'{CACHE}/ubuntu/{s}_{v.replace(":", "%3a")}'
    idx = d + '/.files'
    if not os.path.exists(idx):
        e = lp(LP + '?' + urllib.parse.urlencode({'ws.op': 'getPublishedSources', 'source_name': s, 'version': v, 'exact_match': 'true'}))
        if not e['entries']:
            die(f'Launchpad has no source {s} {v}')
        fs = lp(e['entries'][0]['self_link'] + '?ws.op=sourceFileUrls&include_meta=true')
        os.makedirs(d, exist_ok=True)
        with open(idx + '.part', 'w') as f:
            f.writelines(f'{x["sha256"]} {x["url"]}\n' for x in fs)
        os.replace(idx + '.part', idx)
    out = []
    for l in open(idx):
        sha, url = l.split()
        out.append(fetch(url, d + '/' + urllib.parse.unquote(url.rsplit('/', 1)[1]), sha))
    if not any(p.endswith('.dsc') for p in out):
        die(f'{s} {v}: no .dsc')
    return sv, out


# ---- FreeDOS: the packages (binaries + SOURCE/) of what is installed on the disk New Machine copies ----
def freedos(osad, tmp):
    img = tmp + '/fd.img'
    run('python3', 'tools/osad.py', 'copy-out', osad, img)
    part = f'{img}@@{int.from_bytes(open(img, "rb").read(512)[454:458], "little") * 512}'
    env = dict(os.environ, MTOOLS_SKIP_CHECK='1')
    have = sorted(p.rsplit('/', 1)[1][:-4].lower() for p in run('mdir', '-b', '-i', part, '::/FREEDOS/PACKAGES', env=env).decode().split()
                  if p.upper().endswith('.LST'))
    if len(have) < 20:
        die('FreeDOS: no package list on the disk')
    d = CACHE + '/freedos'
    if not all(os.path.exists(f'{d}/{p}.zip') for p in have):
        z = fetch(FREEDOS_ZIP[0], CACHE + '/' + os.path.basename(FREEDOS_ZIP[0]), FREEDOS_ZIP[1])
        with zipfile.ZipFile(z) as Z:
            iso = Z.extract(next(n for n in Z.namelist() if n.lower().endswith('.iso')), tmp)
        run('7z', 'x', '-y', '-o' + tmp + '/iso', iso, 'packages')
        cd = {f.lower(): os.path.join(r, f) for r, _, fs in os.walk(tmp + '/iso') for f in fs}
        os.makedirs(d, exist_ok=True)
        for p in have:
            if p + '.zip' not in cd:
                die(f'FreeDOS: {p} is installed on the disk but not a package of the LiveCD')
            shutil.copyfile(cd[p + '.zip'], f'{d}/{p}.zip')
    ver = lambda t: (re.search(r'^version:\s*(.*?)\s*$', t, re.M | re.I) or [0, ''])[1]
    out = []
    for p in have:
        with zipfile.ZipFile(f'{d}/{p}.zip') as Z:
            low = {n.lower(): n for n in Z.namelist()}
            if not any(n.startswith('source/') and not n.endswith('/') for n in low):
                die(f'FreeDOS: the package {p} has no source')
            mine = run('mtype', '-i', part, f'::/FREEDOS/APPINFO/{p.upper()}.LSM', env=env).decode('latin1')
            if ver(mine) != ver(Z.read(low[f'appinfo/{p}.lsm']).decode('latin1')):
                die(f'FreeDOS: {p} on the disk is version {ver(mine)}, the package is another')
        out.append(f'{d}/{p}.zip')
    return out


# ---- the pinned parts ----
def conf(path):
    return dict(l.strip().split('=', 1) for l in open(path) if '=' in l and not l.startswith('#'))


def parts(payload, tmp):
    """[(name in the tar, path)]"""
    out = []
    kv = conf('appliance/kernel/VERSION')['KVER']
    if f'version {kv} '.encode() not in open(payload + '/bzImage', 'rb').read(1 << 16) and \
            kv.encode() + b' ' not in open(payload + '/bzImage', 'rb').read(1 << 16):
        die(f'boot/bzImage is not Linux {kv} (appliance/kernel/VERSION)')
    if not os.path.exists(f'appliance/kernel/linux-{kv}.tar.xz'):
        run('sh', 'appliance/kernel/fetch.sh')
    out.append((f'linux/linux-{kv}.tar.xz', f'appliance/kernel/linux-{kv}.tar.xz'))
    run('sh', 'appliance/busybox/fetch.sh')
    b = f'busybox-{conf("appliance/busybox/VERSION")["BBVER"]}.tar.bz2'
    out.append(('busybox/' + b, 'appliance/busybox/' + b))
    # both GRUBs (ours = the version before «+osa» with tools/grub's patches · BOOTX64.EFI = this computer's) · the shim · the glibc in BusyBox
    grub = open('build/grub-osa/VERSION').read().strip().split('+osa')[0]
    deb = pkg_source(['grub-efi-amd64-bin', 'shim-signed', 'libc6-dev'])
    sv = run('dpkg-query', '-W', '-f', '${Version}', 'shim-signed').decode().split('+', 1)[1]
    want = {('grub2-unsigned', grub): 'grub', deb['grub-efi-amd64-bin']: 'grub', deb['shim-signed']: 'shim',
            ('shim', sv): 'shim', deb['libc6-dev']: 'busybox/glibc'}
    for k, where in want.items():
        out += [(f'{where}/{os.path.basename(p)}', p) for p in ubuntu(k)[1]]
    # OpenGLide: the commit tools/glide-host/build.sh takes (its patch is in OS Adapter's own source)
    rev = re.search(r'checkout -q (\w+)', open('tools/glide-host/build.sh').read())[1]
    g = f'{CACHE}/openglide-{rev}.tar.gz'
    if not os.path.exists(g):
        if not os.path.isdir('build/glide/src/.git'):
            die('no build/glide/src (tools/glide-host/build.sh)')
        run('git', '-C', 'build/glide/src', 'archive', '--format=tar.gz', f'--prefix=openglide-{rev}/', '-o', os.path.abspath(g), rev, 'openglide', 'LICENSE')
    out.append(('openglide/' + os.path.basename(g), g))
    out.append(('freefont/' + os.path.basename(FREEFONT[0]), fetch(FREEFONT[0], CACHE + '/' + os.path.basename(FREEFONT[0]), FREEFONT[1])))
    out += [('freedos/' + os.path.basename(p), p) for p in freedos(payload + '/FREEDOS/FDOS14.OSAD', tmp)]
    return sorted(set(out))


# ---- the Windows setup.exe ----
SDL2 = ('https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-2.32.10.tar.gz',
        '5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165', b'2\0,\0 \0003\0002\0,\0 \0001\0000\0,')     # … its DLL's version (UTF-16)
MSYS2 = 'https://repo.msys2.org/mingw/sources/'


def win_packages():
    return run(os.path.dirname(os.path.abspath(__file__)) + '/osa-tool.sh', 'win-packages').decode().strip()


def msys2(want):
    """{sha256: name} of files taken from MSYS2 → {name: (package base, version, PKGBUILD sha)}, by the packages kept (tools/tools.conf win-packages)"""
    got, dl = {}, win_packages()
    for p in sorted(glob.glob(dl + '/*.pkg.tar.zst') + glob.glob(os.path.dirname(dl) + '/msys2-ucrt*/*.pkg.tar.zst')):
        members = [m for m in run('tar', 'tf', p).decode().split('\n') if m.rsplit('/', 1)[-1] in want.values()]
        if not members:
            continue
        info = dict(l.split(' = ', 1) for l in run('tar', 'xOf', p, '.BUILDINFO').decode().splitlines() if ' = ' in l)
        for m in members:
            n = want.get(hashlib.sha256(run('tar', 'xOf', p, m)).hexdigest())
            if n:
                got[n] = (info['pkgbase'], info['pkgver'], info['pkgbuild_sha256sum'])
    return got


def msys2_source(b):
    base, ver, pkgbuild = b
    d = CACHE + '/msys2'
    p = f'{d}/{base}-{ver}.src.tar.zst'
    if not os.path.exists(p):
        os.makedirs(d, exist_ok=True)
        run('curl', '-sSfL', '--retry', '3', '-o', p + '.part', f'{MSYS2}{base}-{ver.replace(":", "~")}.src.tar.zst')
        os.replace(p + '.part', p)
    if hashlib.sha256(run('tar', 'xOf', p, base + '/PKGBUILD')).hexdigest() != pkgbuild:
        os.remove(p)
        die(f'{base} {ver}: this source is not what the package was built from (PKGBUILD)')
    return p


def windows(src, out, V):
    base, win = f'{out}/SOURCES-{V}.txt', src + '/win'
    if not os.path.exists(base):
        die(f'no {base} — tools/make-release.sh first: the Windows part only adds to it')
    commit = open(win + '/COMMIT.txt').read().split('\n')
    if commit[1:] != [''] or f'(commit {commit[0]})' not in open(base).read():
        die(f'the Windows programs are built from {" ".join(commit).strip()}, not from the release\'s commit')
    if run('tar', 'xOf', f'{out}/osa-boot-{V}.tar', './PIECES') != open(src + '/payload/PIECES', 'rb').read():
        die('the Windows payload is not the release\'s boot/ (PIECES differ)')
    ff, vg = conf('tools/ffmpeg-win/VERSION'), open('tools/virgl-win/build.sh').read()
    vv, vs = re.search(r'^VER=(\S+)', vg, re.M)[1], re.search(r'^SHA=(\S+)', vg, re.M)[1]
    dk = conf('tools/usbdk/VERSION')
    by, lost, want = {}, [], {}
    for p in sorted(glob.glob(win + '/*.exe') + glob.glob(win + '/*.dll') + glob.glob(win + '/*.msi')):
        n, d = os.path.basename(p), open(p, 'rb').read()
        if n.endswith('-setup.exe') or n == 'osa-vmm-debug.exe':
            continue
        if n in ('osa-vmm.exe', 'osa-install.exe', 'osa-disks.exe', 'osa-manager.exe'):
            k = f'OS Adapter (osa-source-{V}.tar.gz)'
        elif n == 'libglide2x.dll':
            k = f'OpenGLide (osa-source-parts-{V}.tar)'
        elif n.endswith('.msi') and hashlib.sha256(d).hexdigest() == dk['DKSHA256']:
            k = 'UsbDk (as released)'
        elif n == 'SDL2.dll' and SDL2[2] in d:
            k = 'SDL2'
        elif re.match(r'av(codec|format|util)-\d+\.dll$', n) and b'FFmpeg version ' + ff['FFVER'].encode() + b'\0' in d and b'--disable-autodetect' in d:
            k = 'FFmpeg'
        elif n == 'libvirglrenderer-1.dll':
            k = 'virglrenderer'
        elif n == 'libwinpthread-1.dll':
            k = 'mingw-w64 winpthreads (MIT: no source needed)'
        else:
            want[hashlib.sha256(d).hexdigest()] = n
            continue
        by.setdefault(k, []).append(n)
    for l in open(win + '/STATIC-LIBS.txt'):
        sha, n = l.split()
        want[sha] = n.lstrip('*')
    ms = msys2(want)
    lost = sorted(set(want.values()) - set(ms))
    if lost:
        die('no source known for (Windows): ' + ' '.join(lost) + '\n  (MSYS2: keep the .pkg.tar.zst: tools/tools.conf win-packages · FFmpeg: tools/ffmpeg-win)')
    for n, b in ms.items():
        by.setdefault(f'{b[0]} {b[1]} (MSYS2)', []).append(n if n.endswith('.dll') else n + ' (inside osa-vmm.exe)')
    items = [('sdl2/' + os.path.basename(SDL2[0]), fetch(SDL2[0], CACHE + '/' + os.path.basename(SDL2[0]), SDL2[1]))]
    f = f'ffmpeg-{ff["FFVER"]}.tar.xz'
    items.append(('ffmpeg/' + f, fetch('https://ffmpeg.org/releases/' + f, f'{CACHE}/{f}', ff['FFSHA256'])))
    f = f'UsbDk-{dk["DKVER"]}.tar.gz'
    items.append(('usbdk/' + f, fetch(dk['DKSRC'], f'{CACHE}/{f}', dk['DKSRCSHA256'])))
    if 'virglrenderer' in by:
        f = f'virglrenderer-{vv}.tar.bz2'
        kept = win_packages() + '/' + f      # what tools/virgl-win/build.sh built from (GitLab makes archives anew: other bytes, same files)
        if not os.path.exists(f'{CACHE}/{f}') and os.path.exists(kept):
            os.makedirs(CACHE, exist_ok=True)
            shutil.copyfile(kept, f'{CACHE}/{f}')
        items.append(('virglrenderer/' + f, fetch(f'https://gitlab.freedesktop.org/virgl/virglrenderer/-/archive/{vv}/{f}', f'{CACHE}/{f}', vs)))
    with cf.ThreadPoolExecutor(4) as ex:
        items += [('msys2/' + os.path.basename(p), p) for p in ex.map(msys2_source, sorted(set(ms.values())))]
    name = f'osa-source-windows-{V}.tar'
    tar(f'{out}/{name}', name[:-4], items)
    with open(f'{out}/SOURCES-windows-{V}.txt', 'w') as f:
        f.write(f'''OS Adapter {V} for Windows — source code

The setup program holds what the other packages hold (see SOURCES-{V}.txt and the three osa-source files there) and, for Windows,
the programs and libraries below.  {name} has the source code of the libraries; how each is built and with
which changes is in OS Adapter's own source: tools/win-vmm-build.sh · tools/ffmpeg-win · tools/virgl-win · tools/glide-host.

''' + ''.join(f'\n{k}\n' + ''.join(f'    {n}\n' for n in sorted(by[k])) for k in sorted(by, key=str.lower)) + '\n\nSHA-256 of the source files\n\n' +
                ''.join(f'{sha256(p)}  {name[:-4]}/{n}\n' for n, p in sorted(items)))
    for n in (name, f'SOURCES-windows-{V}.txt'):
        print(f'[sources]   {n}  {os.path.getsize(f"{out}/{n}") / 1e6:.1f} MB')


def tar(path, top, items):
    with tarfile.open(path + '.part', 'w') as t:
        for name, p in sorted(items):
            i = t.gettarinfo(p, f'{top}/{name}')
            i.uid = i.gid = 0; i.uname = i.gname = ''; i.mode = 0o644
            with open(p, 'rb') as f:
                t.addfile(i, f)
    os.replace(path + '.part', path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--version', required=True); ap.add_argument('--payload', default='build/payload')
    ap.add_argument('--out', required=True); ap.add_argument('--rev', default='HEAD'); ap.add_argument('--list', action='store_true')
    ap.add_argument('--windows', metavar='SRC')
    a = ap.parse_args()
    V = a.version
    if a.windows:
        return windows(a.windows, a.out, V)
    with tempfile.TemporaryDirectory(dir='build', prefix='sources.') as tmp:
        ird = tmp + '/initramfs'; os.mkdir(ird)
        z = subprocess.run(['bash', '-c', 'set -o pipefail; zstd -dqc < "$1" | (cd "$2" && cpio -id --quiet)', '-', a.payload + '/initramfs.gz', ird])
        if z.returncode or not os.path.exists(ird + '/init'):
            die('cannot unpack initramfs.gz')
        files = inventory(a.payload, ird)
        own = attribute(files)
        debs = sorted({o for o in own.values() if isinstance(o, tuple)})
        print(f'[sources] {len(files)} files shipped · {len(debs)} Ubuntu source packages · every file has its source')
        by = {}
        for n, o in own.items():
            by.setdefault(' '.join(o) if isinstance(o, tuple) else o, []).append(n)
        if a.list:
            for o in sorted(by):
                print(f'{o}: {len(by[o])}  {by[o][0]}')
            return
        with cf.ThreadPoolExecutor(4) as ex:
            ub = [(f'{s}_{v.replace(":", "%3a")}/{os.path.basename(p)}', p) for (s, v), ps in ex.map(ubuntu, debs) for p in ps]
        pt = parts(a.payload, tmp)
        os.makedirs(a.out, exist_ok=True)
        names = [f'osa-source-{V}.tar.gz', f'osa-source-parts-{V}.tar', f'osa-source-ubuntu-{V}.tar']
        top = [f for f in run('git', 'ls-tree', '--name-only', a.rev, 'tools/').decode().split()
               if run('git', 'cat-file', '-t', f'{a.rev}:{f}').strip() == b'blob']
        run('git', 'archive', '--format=tar.gz', f'--prefix=os-adapter-{V}/', '-o', f'{os.path.abspath(a.out)}/{names[0]}', a.rev, *OURS, *top)
        tar(f'{a.out}/{names[1]}', names[1][:-4], pt)
        tar(f'{a.out}/{names[2]}', names[2][:-4], ub)
        for n in names:
            if os.path.getsize(f'{a.out}/{n}') >= GH_MAX:
                die(f'{n} is 2 GiB or more — GitHub will not take it (split it)')
        rev = run('git', 'rev-parse', a.rev).decode().strip()
        with open(f'{a.out}/SOURCES-{V}.txt', 'w') as f:
            f.write(f'''OS Adapter {V} — source code

OS Adapter is free software under the GNU General Public License, version 2, and ships other free software with it.  This is the
complete source code of all of it, for exactly this release:

  {names[0]:32} OS Adapter itself (commit {rev}), with the build scripts, configurations and patches of the parts below:
  {"":32} appliance/kernel (Linux) · appliance/busybox · tools/grub (GRUB) · tools/glide-host (OpenGLide) ·
  {"":32} third_party (SeaBIOS, Munt, Nuked SC-55, Zydis ...).  Build: make SHIP=1 install-payload
  {names[1]:32} the parts taken from their own projects: Linux, BusyBox, GRUB, shim, OpenGLide, FreeDOS, GNU FreeFont
  {names[2]:32} the Ubuntu source packages of the libraries and tools copied from Ubuntu (dpkg-source -x NAME.dsc)

Graphics and network firmware (boot/OSAGPU.SQF, lib/firmware) is the vendors' and comes as binaries only; WHENCE and LICENSES beside it have the terms.


What each shipped file is built from
''')
            for o in sorted(by, key=str.lower):
                ns = by[o]
                f.write(f'\n{o}\n' + ''.join(f'    {n}\n' for n in ns[:40]) + (f'    ... and {len(ns) - 40} more\n' if len(ns) > 40 else ''))
            f.write('\n\nSHA-256 of the source files\n\n')
            for t, items in ((names[1], pt), (names[2], ub)):
                f.writelines(f'{sha256(p)}  {t[:-4]}/{n}\n' for n, p in sorted(items))
        for n in names + [f'SOURCES-{V}.txt']:
            print(f'[sources]   {n}  {os.path.getsize(f"{a.out}/{n}") / 1e6:.1f} MB')


main()
