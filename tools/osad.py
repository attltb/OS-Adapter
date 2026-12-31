#!/usr/bin/env python3
"""tools/osad.py — OSAD delta disk images (§master-delta).

Why: a master used to be the whole run image (1.1-1.7 GB each, 147 of them, on a
data disk whose ntfs3 mount cannot keep sparse files), although most of it is
zeroes and a master derived from another differs from it in tens of MB — and a
library disk's guest-written state (winkit, 5.8 GB) could only have been kept
as another full copy.  An .osad file stores only the 4 KiB chunks that differ
from a PARENT image (or, with no parent, the chunks that are not all zero).

  Parent = another master (.osad or a plain .img), or a frozen library-disk base
  (experiments/masters/libbase/<name>-<sha16>.img — content-addressed, immutable).

Format (little-endian):
  magic "OSAD" · u32 version=1 · u64 total_bytes · u32 chunk (4096) · u32 nruns
  · 32 B identity: sha256 of the EXPANDED content for `make`; for a library-state
    delta (`delta-from-cow`) sha256(parent identity + chunks)
  · 32 B sha256 of the parent's expanded content (zero = no parent)
  · u16 parent_len · parent path (utf-8, relative to this file's directory)
  · nruns × (u64 first_chunk, u32 nchunks)
  · the chunks' bytes, runs in order (the last chunk may be short only if
    total_bytes is not a chunk multiple — it is stored padded, cut on expand).

Commands:
  osad.py make <out.osad> <image> [--parent P [--parent-src RAW]]
                                                  delta of <image> against P (none = vs zero);
                                                  RAW = a plain image with P's content to read
                                                  instead of expanding P (migration: P.osad
                                                  was just made from RAW)
  osad.py expand <in.osad> <out.img>             write the full image (sparse; ext4)
  osad.py copy-out <master> <out.img>             a master (.osad or plain image) as a fresh
                                                  writable run image — the Makefile's open step
  osad.py path <image>                            a raw image path for <image>: itself for an
                                                  .img, else an expanded copy in build/osad-cache/
  osad.py parent <in.osad>                        the absolute path of its parent (rc 1: none)
  osad.py verify <in.osad> <image>                expanded content == <image>?  (sha256)
  osad.py info <in.osad>
  osad.py libbase <lib.img> <name>                the frozen base for a library image:
                                                  experiments/masters/libbase/<name>-<sha16>.img
                                                  (copied once per content version)
  osad.py cow-from-delta <in.osad> <ovl>          fill a §lib-cow overlay (<ovl>.data/.map,
                                                  src/host/disk_blockdev.c) with the delta's chunks
  osad.py save-lib-states <from.ini> <run-dir> <master-prefix> <new.ini>
                                                  each guest library disk's run overlay as
                                                  <prefix>.<name>.osad + `state =` in <new.ini>
  osad.py delta-from-cow <ovl> <base.img> <out.osad>
                                                  the overlay's written sectors as a delta
                                                  against <base.img> (whole chunks, base-filled;
                                                  identity = sha256(parent id + chunks), not
                                                  the expanded content — see delta_from_cow)
"""
import hashlib
import os
import shutil
import struct
import sys
from pathlib import Path

CHUNK = 4096
SECTOR = 512
MAGIC = b"OSAD"
BLK = 4 << 20          # compare/read granularity
ROOT = Path(__file__).resolve().parent.parent
CACHE = ROOT / "build" / "osad-cache"
ZERO32 = bytes(32)


# ---------------------------------------------------------------- header I/O
def read_header(path):
    with open(path, "rb") as f:
        h = f.read(4 + 4 + 8 + 4 + 4 + 32 + 32 + 2)
        if h[:4] != MAGIC:
            raise SystemExit(f"osad: {path}: not an OSAD file")
        ver, total, chunk, nruns = struct.unpack_from("<IQII", h, 4)
        if ver != 1 or chunk != CHUNK:
            raise SystemExit(f"osad: {path}: version {ver} / chunk {chunk} unsupported")
        self_sha = h[24:56]
        parent_sha = h[56:88]
        (plen,) = struct.unpack_from("<H", h, 88)
        parent = f.read(plen).decode()
        runs = [struct.unpack("<QI", f.read(12)) for _ in range(nruns)]
        data_off = f.tell()
    return dict(total=total, nruns=nruns, self_sha=self_sha, parent_sha=parent_sha,
                parent=parent, runs=runs, data_off=data_off)


def parent_abspath(delta_path, hdr):
    # a delta written on Windows has «..\\installed\\X.osad» in it (write_delta puts / there since 2027-01-01)
    return (Path(delta_path).resolve().parent / hdr["parent"].replace("\\", "/")).resolve() if hdr["parent"] else None


def write_delta(out, total, runs_data, self_sha, parent_rel, parent_sha):
    """runs_data: list of (first_chunk, bytes) with len(bytes) a CHUNK multiple."""
    pb = parent_rel.replace("\\", "/").encode()
    tmp = str(out) + ".tmp"
    with open(tmp, "wb") as f:
        f.write(MAGIC + struct.pack("<IQII", 1, total, CHUNK, len(runs_data)))
        f.write(self_sha + (parent_sha or ZERO32))
        f.write(struct.pack("<H", len(pb)) + pb)
        for first, data in runs_data:
            f.write(struct.pack("<QI", first, len(data) // CHUNK))
        for _, data in runs_data:
            f.write(data)
    os.replace(tmp, out)


# ---------------------------------------------------------------- content
def sha_of_image(path):
    """sha256 of an image's content (an .osad: from its header; a frozen library base:
    from the .sha256 file written next to it when it was frozen — it never changes)."""
    if is_osad(path):
        return read_header(path)["self_sha"]
    side = Path(str(path) + ".sha256")
    if side.exists() and side.stat().st_mtime >= Path(path).stat().st_mtime:
        return bytes.fromhex(side.read_text().split()[0])
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(BLK)
            if not b:
                break
            h.update(b)
    return h.digest()


def is_osad(path):
    try:
        with open(path, "rb") as f:
            return f.read(4) == MAGIC
    except OSError:
        return False


def raw_path(path):
    """A raw image file with <path>'s content (expanding an .osad into the cache)."""
    path = Path(path).resolve()
    if not is_osad(path):
        return path
    hdr = read_header(path)
    CACHE.mkdir(parents=True, exist_ok=True)
    out = CACHE / (hdr["self_sha"].hex()[:16] + ".img")
    if not out.exists():
        expand(path, out)
    return out


def _cp(src, dst, *flags):
    """cp FLAGS SRC DST without a shell (a native Windows Python's os.system goes through cmd.exe, which has no
    'single quotes').  Returns '' on success, else what went wrong (cp's own message) — the old «cannot copy parent»
    said nothing of why (11-27, a wnew run on Windows).  No cp at all: Python's copy (not sparse)."""
    import subprocess
    try:
        r = subprocess.run(["cp", *flags, str(src), str(dst)], capture_output=True, text=True)
    except FileNotFoundError:
        try:
            shutil.copyfile(src, dst)
            return ""
        except OSError as e:
            return str(e)
    return "" if r.returncode == 0 else (r.stderr.strip() or f"cp exit {r.returncode}")


def expand(delta, out):
    hdr = read_header(delta)
    out = Path(out)
    tmp = Path(str(out) + ".tmp")
    par = parent_abspath(delta, hdr)
    if par:
        src = raw_path(par)
        # sparse copy of the parent (cp skips its zero runs on ext4)
        err = _cp(src, tmp, "--sparse=always")
        if err:
            raise SystemExit(f"osad: cannot copy parent {src} -> {tmp}: {err}")
        if os.path.getsize(tmp) != hdr["total"]:
            raise SystemExit(f"osad: parent {src} size differs from the delta's")
    else:
        with open(tmp, "wb") as f:
            f.truncate(hdr["total"])
    with open(delta, "rb") as d, open(tmp, "r+b") as f:
        d.seek(hdr["data_off"])
        for first, n in hdr["runs"]:
            data = d.read(n * CHUNK)
            off = first * CHUNK
            end = min(off + len(data), hdr["total"])
            f.seek(off)
            f.write(data[: end - off])
    os.replace(tmp, out)


def _in_use(path):
    """Some process of ours has the file open (a machine that runs on it)."""
    st = os.stat(path)
    for fd in Path("/proc").glob("[0-9]*/fd/*"):
        try:
            s = os.stat(fd)
        except OSError:
            continue
        if (s.st_dev, s.st_ino) == (st.st_dev, st.st_ino):
            return True
    return False


def _extents(fd, size):
    """The data ranges of a sparse file."""
    at = 0
    while at < size:
        try:
            a = os.lseek(fd, at, os.SEEK_DATA)
        except OSError:
            return
        at = os.lseek(fd, a, os.SEEK_HOLE)
        yield a, at


def refresh(master, out):
    """Make <out>, an earlier copy of a master, that master's content again by writing only what differs (§disk-wear — a run copy
    is made at every open: XP was 1.5 GB each time, and only a few MB of it had changed).  Every byte is compared: what the
    copy was before does not matter.  Returns the bytes written, or None = it cannot be done here, make a fresh copy (no such
    file · another size · another name for the same file · a machine runs on it · no sparse-file calls)."""
    out = Path(out)
    if not hasattr(os, "SEEK_DATA") or not os.path.isdir("/proc/self/fd") or out.is_symlink() or not out.is_file():
        return None
    if is_osad(master):
        hdr = read_header(master)
        par, total, runs, off = parent_abspath(master, hdr), hdr["total"], [], hdr["data_off"]
        for first, n in hdr["runs"]:
            runs.append((first * CHUNK, min((first + n) * CHUNK, total), off))
            off += n * CHUNK
        base = raw_path(par) if par else None
        if base and os.path.getsize(base) != total:
            return None
    else:
        base, total, runs = Path(master), os.path.getsize(master), []
    st = out.stat()
    if st.st_size != total or st.st_nlink != 1 or _in_use(out):
        return None
    step, wrote = 1 << 20, 0
    runs.sort()
    os.chmod(out, st.st_mode | 0o200)
    with open(out, "r+b", buffering=0) as o, open(base or os.devnull, "rb") as b, open(master, "rb") as d:
        blocks = set()
        for src in ([o, b] if base else [o]):
            for x, y in _extents(src.fileno(), total):
                blocks.update(range(x // step, (y - 1) // step + 1))
        for x, y, _ in runs:
            blocks.update(range(x // step, (y - 1) // step + 1))
        r = 0
        for k in sorted(blocks):
            lo, hi = k * step, min((k + 1) * step, total)
            want = bytearray(os.pread(b.fileno(), hi - lo, lo)) if base else bytearray(hi - lo)
            while r < len(runs) and runs[r][1] <= lo:
                r += 1
            i = r
            while i < len(runs) and runs[i][0] < hi:
                x, y, off = runs[i]
                p, q = max(x, lo), min(y, hi)
                want[p - lo:q - lo] = os.pread(d.fileno(), q - p, off + p - x)
                i += 1
            have = os.pread(o.fileno(), hi - lo, lo)
            if have == want:
                continue
            c = 0
            while c < hi - lo:                          # the runs of 4 KB pieces that differ
                if have[c:c + CHUNK] == want[c:c + CHUNK]:
                    c += CHUNK
                    continue
                e = c + CHUNK
                while e < hi - lo and have[e:e + CHUNK] != want[e:e + CHUNK]:
                    e += CHUNK
                piece = bytes(want[c:min(e, hi - lo)])
                if os.pwrite(o.fileno(), piece, lo + c) != len(piece):
                    raise SystemExit(f"osad: cannot write {out}")
                wrote += len(piece)
                c = e
    return wrote


def make(out, image, parent=None, parent_src=None):
    image = Path(image)
    total = os.path.getsize(image)
    runs, cur_first, cur = [], None, bytearray()
    h = hashlib.sha256()
    pf = open(parent_src or raw_path(parent), "rb") if parent else None
    if pf and os.path.getsize(pf.name) != total:
        raise SystemExit(f"osad: parent size {os.path.getsize(pf.name)} != image size {total}")
    zero = bytes(CHUNK)
    with open(image, "rb") as f:
        off = 0
        while off < total:
            b = f.read(BLK)
            h.update(b)
            p = pf.read(len(b)) if pf else None
            if (p is not None and b == p) or (p is None and b.count(0) == len(b)):
                if cur_first is not None:
                    runs.append((cur_first, bytes(cur))); cur_first, cur = None, bytearray()
                off += len(b)
                continue
            for i in range(0, len(b), CHUNK):
                c = b[i:i + CHUNK]
                same = (c == p[i:i + CHUNK]) if p is not None else (c == zero[:len(c)])
                ci = (off + i) // CHUNK
                if same:
                    if cur_first is not None:
                        runs.append((cur_first, bytes(cur))); cur_first, cur = None, bytearray()
                else:
                    if cur_first is None:
                        cur_first = ci
                    cur += c + bytes(CHUNK - len(c))
            off += len(b)
    if cur_first is not None:
        runs.append((cur_first, bytes(cur)))
    if pf:
        pf.close()
    rel = os.path.relpath(Path(parent).resolve(), Path(out).resolve().parent) if parent else ""
    write_delta(out, total, runs, h.digest(), rel, sha_of_image(parent) if parent else None)
    stored = sum(len(d) for _, d in runs)
    print(f"osad: {out}: {stored / 1e6:.1f} MB stored of {total / 1e6:.1f} MB"
          f"{' (parent ' + rel + ')' if parent else ''}")


def verify(delta, image):
    hdr = read_header(delta)
    got = sha_of_image(raw_path(delta))
    want = sha_of_image(image)
    ok = got == want == hdr["self_sha"]
    print(f"osad: verify {delta} vs {image}: {'OK' if ok else 'MISMATCH'}")
    return ok


def libbase(lib_img, name):
    sha = sha_of_image(lib_img).hex()[:16]
    d = ROOT / "experiments" / "masters" / "libbase"
    d.mkdir(parents=True, exist_ok=True)
    out = d / f"{name}-{sha}.img"
    if not out.exists():
        full = sha_of_image(lib_img).hex()
        shutil.copyfile(lib_img, str(out) + ".tmp")
        os.replace(str(out) + ".tmp", out)
        Path(str(out) + ".sha256").write_text(full + "\n")
        print(f"osad: froze library base {out}", file=sys.stderr)
    return out


def _sparse(f):
    """Windows: mark a new file sparse before it is grown — NTFS would otherwise write zeros up to every write past
    the end (a 4 GB overlay filled whole · compat.c §win-sparse is the VMM's side of it).  Elsewhere a no-op."""
    if sys.platform != "win32":
        return
    import ctypes, msvcrt
    from ctypes import wintypes
    out = wintypes.DWORD()
    ctypes.windll.kernel32.DeviceIoControl(wintypes.HANDLE(msvcrt.get_osfhandle(f.fileno())), 0x000900C4,
                                           None, 0, None, 0, ctypes.byref(out), None)   # FSCTL_SET_SPARSE


def cow_from_delta(delta, ovl):
    """Pre-fill a §lib-cow overlay pair from a delta whose parent is the overlay's base."""
    hdr = read_header(delta)
    total = hdr["total"]
    sectors = total // SECTOR
    bitmap = bytearray((sectors + 7) // 8)
    with open(delta, "rb") as d, open(f"{ovl}.data", "wb") as f:
        if sys.platform == "win32":
            # the CRT's chsize (behind truncate) WRITES the zeros, sparse flag or not (48 s for 4 GB on this PC's HDD):
            # sparse file, then its size by one byte at the end — the rest stays a hole
            _sparse(f)
            f.seek(total - 1); f.write(bytes(1))
        else:
            f.truncate(total)
        d.seek(hdr["data_off"])
        for first, n in hdr["runs"]:
            data = d.read(n * CHUNK)
            off = first * CHUNK
            end = min(off + len(data), total)
            f.seek(off)
            f.write(data[: end - off])
            for s in range(off // SECTOR, end // SECTOR):
                bitmap[s >> 3] |= 1 << (s & 7)
    with open(f"{ovl}.map", "wb") as m:
        m.write(bitmap)


def delta_from_cow(ovl, base, out):
    """The overlay's written sectors as a delta against <base> (chunks merged with base).
    A chunk is 8 sectors = exactly one byte of the overlay's map.
    <base> may be a master .osad (§run-cow — a wnew run's C: overlay, make-repro.sh): its content is read
    from the expanded copy in the cache, and the delta's parent is the .osad itself."""
    src = raw_path(base)
    total = os.path.getsize(src)
    mp = Path(f"{ovl}.map").read_bytes()
    runs, cur_first, cur = [], None, bytearray()
    with open(f"{ovl}.data", "rb") as od, open(src, "rb") as bf:
        for ci, byte in enumerate(mp):
            if not byte:
                if cur_first is not None:
                    runs.append((cur_first, bytes(cur))); cur_first, cur = None, bytearray()
                continue
            bf.seek(ci * CHUNK); c = bytearray(bf.read(CHUNK))
            od.seek(ci * CHUNK); o = od.read(CHUNK)
            for k in range(8):
                if byte >> k & 1:
                    c[k * SECTOR:(k + 1) * SECTOR] = o[k * SECTOR:(k + 1) * SECTOR]
            if cur_first is None:
                cur_first = ci
            cur += bytes(c) + bytes(CHUNK - len(c))
    if cur_first is not None:
        runs.append((cur_first, bytes(cur)))
    # Identity of a library-state delta = sha256(parent identity + its chunks) — the
    # expanded content would mean re-reading the whole base (GBs) at every promote.
    pid = sha_of_image(base)
    h = hashlib.sha256(pid)
    for first, data in runs:
        h.update(struct.pack("<Q", first)); h.update(data)
    rel = os.path.relpath(Path(base).resolve(), Path(out).resolve().parent)
    write_delta(out, total, runs, h.digest(), rel, pid)
    stored = sum(len(d) for _, d in runs)
    print(f"osad: {out}: {stored / 1e6:.1f} MB of library state (parent {rel})")


def _cfg(*args):
    import subprocess
    r = subprocess.run([sys.executable, str(ROOT / "tools" / "config.py"), *args], capture_output=True, text=True,
                       cwd=ROOT)
    if r.returncode:
        raise SystemExit(f"osad: config.py {' '.join(args)} failed: {r.stderr.strip()}")
    return r.stdout


def _with_state(ini, name, state):
    """The text of a v3 ini where asset `name` sits in its slot with the saved `state`: the slot names a [disk.*]
    (`primary_slave = hdd doskit`) and that section says `image = doskit:` · `state = …`."""
    import re
    has = re.search(rf"(?ms)^\[disk\.[^]]+\]\n(?:(?!\[).*\n)*?image\s*=\s*{re.escape(name)}:[ \t]*\n", ini)
    if has:
        end = re.compile(r"(?m)^\[").search(ini, has.end())
        end = end.start() if end else len(ini)
        rest = re.sub(r"(?m)^state\s*=.*\n", "", ini[has.end():end])
        return f"{ini[:has.end()]}state = {state}\n{rest}{ini[end:]}"
    new, n = re.subn(rf"(?m)^(\w+\s*=\s*(?:hdd|storage)\s+{re.escape(name)}):(?=\s|$)", r"\1", ini)
    if n != 1 or f"[disk.{name}]" in ini:
        raise SystemExit(f"osad: no slot with `hdd {name}:` in the ini")
    return re.sub(r"(?m)^\[machine\]", lambda _: f"[disk.{name}]\nimage = {name}:\nstate = {state}\n\n[machine]", new, count=1)


def save_lib_states(from_ini, run_img, prefix, new_ini):
    """§master-delta — keep each kind = guest library disk's guest writes (this run's §lib-cow
    overlay, <run>.lib/<image>.cow) with a master: a delta against a FROZEN copy of the library
    version the run used (once per version), written as <prefix>.<name>.osad, and `state =`
    in <new_ini> for that disk (replacing a state <from_ini> carried)."""
    os.chdir(ROOT)
    libdir = Path(str(run_img).rstrip("/")[:-4] + ".lib") if str(run_img).endswith(".img") else Path(str(run_img).rstrip("/") + ".lib")
    states = dict(l.split(None, 1) for l in _cfg("lib-states", from_ini).split("\n") if l.strip())
    for limg in [l for l in _cfg("lib-copies", from_ini).split("\n") if l.strip()]:
        name = Path(limg).stem
        ovl = libdir / (Path(limg).name + ".cow")
        mp = Path(f"{ovl}.map")
        if not mp.exists() or not any(mp.read_bytes()):
            continue
        if limg in states:
            base = parent_abspath(states[limg].strip(), read_header(states[limg].strip()))
        else:
            if Path(limg).stat().st_mtime > mp.stat().st_mtime:
                raise SystemExit(f"osad: {limg} was rebuilt after this run — its overlay no longer matches")
            base = libbase(limg, name)
        out = f"{prefix}.{name}.osad"
        delta_from_cow(ovl, base, out)
        Path(new_ini).write_text(_with_state(Path(new_ini).read_text(), name, out))
        print(f"osad: library state {name} -> {out}")


def main(a):
    if len(a) >= 3 and a[0] == "make":
        par = a[a.index("--parent") + 1] if "--parent" in a else None
        src = a[a.index("--parent-src") + 1] if "--parent-src" in a else None
        make(a[1], a[2], par, src)
    elif len(a) == 3 and a[0] == "expand":
        expand(a[1], a[2])
    elif len(a) == 3 and a[0] == "copy-out":
        # a master (an .osad or a plain image) as a fresh, writable run image · an earlier copy there: only what differs is written
        n = refresh(a[1], a[2])
        if n is not None:
            print(f"osad: {a[2]}: {n / 1e6:.1f} MB differed, written again")
            return 0
        Path(a[2]).unlink(missing_ok=True)
        if is_osad(a[1]):
            expand(a[1], a[2])
        else:
            err = _cp(a[1], a[2], "--reflink=auto", "--sparse=always")
            if err:
                print(f"osad: copy-out {a[1]} -> {a[2]}: {err}", file=sys.stderr)
                return 1
    elif len(a) == 2 and a[0] == "parent":
        h = read_header(a[1])
        if not h["parent"]:
            return 1
        print(parent_abspath(a[1], h))
    elif len(a) == 2 and a[0] == "path":
        print(raw_path(a[1]))
    elif len(a) == 3 and a[0] == "verify":
        return 0 if verify(a[1], a[2]) else 1
    elif len(a) == 2 and a[0] == "info":
        h = read_header(a[1])
        stored = sum(n for _, n in h["runs"]) * CHUNK
        print(f"total {h['total']}  stored {stored}  runs {h['nruns']}  "
              f"self {h['self_sha'].hex()[:16]}  parent {h['parent'] or '-'}")
    elif len(a) == 3 and a[0] == "libbase":
        print(libbase(a[1], a[2]))
    elif len(a) == 3 and a[0] == "cow-from-delta":
        cow_from_delta(a[1], a[2])
    elif len(a) == 5 and a[0] == "save-lib-states":
        save_lib_states(a[1], a[2], a[3], a[4])
    elif len(a) == 4 and a[0] == "delta-from-cow":
        delta_from_cow(a[1], a[2], a[3])
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
