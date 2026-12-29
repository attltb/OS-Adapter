#!/usr/bin/env python3
"""tools/ship-names.py PATH… — does anything we hand out carry this computer's names?  (the account · the host name · the home folder)

They get in through compilers (debug info · __FILE__), version strings (the kernel's banner, SeaBIOS), package headers and archive owners.
PATH = a file or a folder (searched through).  Looks inside .gz · zstd (the initramfs) · squashfs · .deb; everything else as it is — so
a setup.exe (LZMA) says nothing: give the files that went into it.  ASCII and UTF-16, any case.  Exit 1 and the places if found.
tools/make-installers.sh and tools/make-release.sh stop on it.
"""
import gzip, os, pwd, re, shutil, socket, subprocess, sys, tempfile

GENERIC = {"root", "user", "ubuntu", "fedora", "debian", "admin", "build", "builder", "runner", "linux", "localhost", "vagrant"}
me = pwd.getpwuid(os.getuid())
names = {n for n in (me.pw_name, socket.gethostname()) if len(n) >= 4 and n.lower() not in GENERIC}
if me.pw_dir.count("/") > 1:
    names.add(me.pw_dir + "/")
needles = [(n, e) for n in sorted(names) for e in (n.lower().encode(), n.lower().encode("utf-16-le"))]
KEEP = max((len(b) for _, b in needles), default=1) + 40
found = 0


def scan(f, label):
    """the first place of each file is enough"""
    global found
    tail = b""
    while c := f.read(1 << 24):
        d = tail + c
        low = d.lower()
        for _, b in needles:
            i = low.find(b)
            if i >= 0:
                s = re.sub(rb"[^\x20-\x7e]+", b" ", d[max(0, i - 30):i + len(b) + 30].replace(b"\0", b"")).decode()
                print(f"  ★{label}: …{s.strip()}…")
                found += 1
                return True
        tail = d[-KEEP:]
    return False


def piped(cmd, label):
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    hit = scan(p.stdout, label)
    p.stdout.close()
    if p.wait() and not hit:                        # (after a hit it is only the pipe we closed)
        sys.exit(f"ship-names: {cmd[0]} could not read {label}")


def one(p):
    with open(p, "rb") as f:
        m = f.read(8)
        f.seek(0)
        scan(f, p)
    if m[:2] == b"\x1f\x8b":
        with gzip.open(p) as f:
            scan(f, p + " (inside)")
    elif m[:4] == b"\x28\xb5\x2f\xfd":
        piped(["zstdcat", p], p + " (inside)")
    elif m[:7] == b"!<arch>" and p.endswith(".deb"):
        piped(["dpkg-deb", "--fsys-tarfile", p], p + " (inside)")
    elif m[:4] == b"hsqs":
        t = tempfile.mkdtemp(dir=os.path.dirname(os.path.abspath(p)))
        try:
            subprocess.run(["unsquashfs", "-q", "-n", "-f", "-d", t + "/x", p], check=True, stdout=subprocess.DEVNULL)
            walk(t + "/x")
        finally:
            shutil.rmtree(t)


def walk(p):
    if not os.path.isdir(p):
        return one(p)
    for r, _, fs in os.walk(p, followlinks=False):
        for f in sorted(fs):
            q = os.path.join(r, f)
            if os.path.isfile(q) and not os.path.islink(q):
                one(q)


if len(sys.argv) < 2:
    sys.exit(__doc__)
for a in sys.argv[1:]:
    if not os.path.exists(a):
        sys.exit(f"ship-names: no {a}")
    walk(a)
print(f"[ship-names] {found} place(s) carry this computer's names" if found else "[ship-names] OK")
sys.exit(1 if found else 0)
