#!/usr/bin/env python3
"""tools/assets.py — the library assets: where each one is, its volume number, and how to get what it needs.

One asset = one name = one source folder (docs/oracle/DESIGN-EXPERIMENT-INI.md §자산).  The folder is the original;
experiments/lib/<name>.img is a product baked from it when a run wants a disk (tools/disks/build-disk.sh).

    tools/assets.py                      every asset: where it is, and which of its files are not here (and how to get them)
    tools/assets.py get <name> [file]    download what [get] has an address for (checked against its SHA-256)
    tools/assets.py dir <name>           its folder (absolute)
    tools/assets.py guid <name>          the GPT partition GUID its baked image carries (kind = media)
    tools/assets.py signature <name>     «<MBR signature> <volume serial>» of its baked image (kind = guest)

The folder, first hit wins:  OSA_ASSET_<name>=<folder> (environment, else osa-paths.local.conf; «-» in a name = «_»)
                             experiments/lib/<name>/
tools/disks/<name>/disk.ini (optional, tracked):
    [disk]  what to bake — keys in tools/disks/build-disk.sh's header.  Here too: guid · signature · volser =
            a fixed number instead of the computed one.
    [get]   what must be in the folder for the inis to run, one line per file (path in the folder · «.» = the whole folder):
              <file> = https://….iso sha256:<hex>          the file itself, or a .zip that holds it
              <file> = own ; <where it comes from>         cannot be downloaded: a commercial disc you have, …
              <file> = build ; <command>                   made from this repository
"""
import configparser
import hashlib
import os
import re
import shutil
import sys
import tempfile
import urllib.request
import uuid
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LIB_DIR = "experiments/lib"
# The volume number is computed from the name, so a run that attaches the FOLDER needs no baked image to know it.
# ★Never change this value: every baked image and every saved `gpt:<guid>:/…` reference would stop matching.
_GUID_SPACE = uuid.UUID("6f1d3c52-8a47-5e0b-9c3e-0a5ada97e201")


def _local_conf(key: str) -> str:
    try:
        text = (ROOT / "osa-paths.local.conf").read_text(encoding="utf-8")
    except OSError:
        return ""
    m = re.findall(rf"^\s*{re.escape(key)}=(\S*)", text, re.M)
    return m[-1].strip("\"'") if m else ""


def own_folder(name: str) -> str:
    """OSA_ASSET_<name>, "" when not set."""
    var = "OSA_ASSET_" + name.replace("-", "_")
    v = os.environ.get(var) or _local_conf(var)
    return str(ROOT / os.path.expanduser(v)) if v else ""       # an absolute v replaces ROOT


def folder(name: str) -> str:
    return own_folder(name) or str(ROOT / LIB_DIR / name)


def disk_ini(name: str, section: str = "disk") -> dict:
    ini = ROOT / "tools" / "disks" / name / "disk.ini"
    c = configparser.ConfigParser(delimiters=("=",), comment_prefixes=(";", "#"), interpolation=None,
                                  inline_comment_prefixes=(";", "#") if section == "disk" else None)
    c.optionxform = str
    c.read(ini, encoding="utf-8")
    return {k: v.strip() for k, v in c[section].items()} if section in c else {}


def kind(name: str) -> str:
    return disk_ini(name).get("kind") or "media"


def guid(name: str) -> str:
    return (disk_ini(name).get("guid") or str(uuid.uuid5(_GUID_SPACE, name))).lower()


def signature(name: str) -> tuple:
    """(MBR signature, FAT volume serial) of a kind = guest disk — how a machine's slot, and a snapshot, know the disk.
    They stay the same however often it is baked."""
    d, u = disk_ini(name), uuid.uuid5(_GUID_SPACE, name).hex.upper()
    return d.get("signature") or u[:8], d.get("volser") or u[8:16]


def label(name: str) -> str:
    return disk_ini(name).get("label") or name.upper()


def folder_volume(name: str) -> str:
    """The asset as an OSA_FOLDER_VOLUMES entry (src/fs/volume.c scan_folder_volumes)."""
    return f"{guid(name)}|{label(name)}|{folder(name)}"


def names() -> list:
    out = {p.parent.name for p in (ROOT / "tools" / "disks").glob("*/disk.ini")}
    lib = ROOT / LIB_DIR
    if lib.is_dir():
        out |= {p.name for p in lib.iterdir() if p.is_dir() and not p.name.startswith((".", "__"))}
    return sorted(out)


def how_to_get(name: str, path: str = ".") -> str:
    """One line: how the file `path` of the asset (or the whole folder) is got."""
    g = disk_ini(name, "get")
    path = path.strip("/") or "."
    v = g.get(path) or g.get(".")
    if v is None:
        n = sum(1 for x in g.values() if x.startswith("http"))
        return f"tools/assets.py get {name}" if path == "." and n else \
            f"tools/disks/{name}/disk.ini [get] says what goes in {folder(name)}/" if g else f"put it in {folder(name)}/"
    how, _, note = v.partition(";")
    how, note = how.strip(), note.strip()
    if how.startswith("http"):
        return f"tools/assets.py get {name} '{path}'"
    if how == "build":
        return f"make it: {note}"
    return f"{note} → {os.path.normpath(os.path.join(folder(name), path))}"


def missing(name: str) -> list:
    """[(file, how to get it)] for the [get] files that are not there."""
    d = folder(name)
    out = [(f, how_to_get(name, f)) for f in disk_ini(name, "get")
           if not (os.path.isdir(d) if f == "." else os.path.exists(os.path.join(d, f)))]
    if not out and not os.path.isdir(d) and kind(name) != "image":
        out.append((".", how_to_get(name)))
    return out


def _sha256(path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while b := f.read(1 << 20):
            h.update(b)
    return h.hexdigest()


def get(name: str, only: str = "") -> int:
    g = disk_ini(name, "get")
    if only and only not in g:
        print(f"assets: tools/disks/{name}/disk.ini [get] has no «{only}»", file=sys.stderr)
        return 1
    rc = 0
    for f, v in g.items():
        if only and f != only:
            continue
        out = Path(folder(name)) / f
        m = re.fullmatch(r"(https?://\S+)\s+sha256:([0-9a-fA-F]{64})", v.partition(";")[0].strip())
        if out.exists() and f != ".":
            print(f"{name}: {f} is here")
            continue
        if not m:
            if only or not out.exists():
                print(f"{name}: {f} — {how_to_get(name, f)}", file=sys.stderr)
                rc = 1 if only else rc
            continue
        url, want = m.groups()
        out.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=out.parent) as t:      # same filesystem: the last step is a rename
            dl = Path(t) / "download"
            print(f"{name}: {f} ← {url}")
            req = urllib.request.Request(url, headers={"User-Agent": "curl/8"})
            with urllib.request.urlopen(req, timeout=60) as r, open(dl, "wb") as o:
                shutil.copyfileobj(r, o, 1 << 20)
            if url.endswith(".zip") and not f.endswith(".zip"):
                with zipfile.ZipFile(dl) as z, open(Path(t) / "file", "wb") as o:
                    hit = [n for n in z.namelist() if ("/" + n).lower().endswith(("/" + f).lower())] \
                        or [n for n in z.namelist() if n.rsplit("/", 1)[-1] == out.name]
                    if len(hit) != 1:
                        print(f"assets: {url} does not hold one {out.name}", file=sys.stderr)
                        return 1
                    with z.open(hit[0]) as i:
                        shutil.copyfileobj(i, o, 1 << 20)
                dl = Path(t) / "file"
            if (got := _sha256(dl)) != want.lower():
                print(f"assets: {f} from {url} is not the file it should be (sha256 {got})", file=sys.stderr)
                return 1
            os.replace(dl, out)
    return rc


def main() -> int:
    sys.stdout.reconfigure(newline="\n")
    a = sys.argv[1:]
    if not a:
        for n in names():
            own = "   (OSA_ASSET_*)" if own_folder(n) else ""
            k, d = kind(n), folder(n)
            where = d if os.path.isdir(d) else "made by its build step" if k == "image" else "—  not here"
            print(f"{n:<12} {k:<6} {where}{own}")
            for f, how in missing(n):
                print(f"{'':<12} {'':<6}   no {f if f != '.' else 'folder'}: {how}")
        return 0
    if a[0] == "get" and len(a) in (2, 3):
        return get(*a[1:])
    if a[0] in ("dir", "guid", "signature") and len(a) == 2:
        print({"dir": folder, "guid": guid, "signature": lambda n: " ".join(signature(n))}[a[0]](a[1]))
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
