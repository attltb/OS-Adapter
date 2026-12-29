"""tools/ini_v3.py — reads an experiment ini in the v3 form (docs/oracle/DESIGN-EXPERIMENT-INI.md) for tools/config.py.

lower() turns it into the sections config.py works on inside (the v2 form), which only the code sees:

    [machine]                            → [NVME.boot.main]  (+ [NVME.boot], our own boot disk)
    [disk.c]                             → [IMG.c]
    primary_master = hdd c               → primary_master = hdd · primary_master_target = IMG.c
    primary_slave = hdd doskit:          → [USB.doskit] disk = doskit   · primary_slave_target = USB.doskit
    secondary_master = cd media:/a.cue   → [AHCI.media] disk = media    · secondary_master_media = AHCI.media:/a.cue
    [experiment] picker = media          → [AHCI.media] disk = media
    [host.usb.x] image = …               → [USB.x]

What the file leaves out is filled in here: smp · cpu · timeout, the appliance's memory and cores.
"""
import configparser

import assets
import devspec

BOOT, INST = "NVME.boot", "NVME.boot.main"
_BUS = {"usb": "USB", "sata": "AHCI", "nvme": "NVME", "ide": "IDE"}
AXES = ("qemu", "86box", "bochs", "dosbox", "dosbox-x")
# keys whose value on that axis is the other program's word, not one of ours: config.py resolve carries them past our checks
_AXIS_WORDS = {"qemu": ("cpu_model", "onboard_audio")}
_DEV_SLOTS = {sl.name for m in devspec.MACHINES for sl in m.slots}
_DEFAULTS = {"timeout": "0", "smp": "1", "cpu": "host"}
_KEYS = {
    "experiment": {"schema", "name", "description", "picker", "rtc_seed"},
    "install": {"boot", "machines"},
    "host": {"ram_mb", "smp"},
    "disk": {"image", "size_mb", "blank_style", "state"},
    "host.": {"image", "device"},
}


class Bad(SystemExit):
    pass


def _cfg() -> configparser.ConfigParser:
    c = configparser.ConfigParser(interpolation=None)
    c.optionxform = str
    return c


def _asset(ref: str, where: str) -> tuple:
    """`name:` → (name, "") · `name:/path` → (name, "/path") · anything else → None."""
    name, colon, path = ref.partition(":")
    if not colon or "/" in name:
        return None
    if name not in assets.names():
        raise Bad(f"{where}: no asset «{name}» — tools/assets.py lists them")
    if path and not path.startswith("/"):
        raise Bad(f"{where}: `{ref}` — a file of an asset is `{name}:/path`")
    return name, path


def _host_ram(guest_mb: str) -> str:
    """The appliance's memory for a guest of that size."""
    mb = int(guest_mb) if guest_mb.isdigit() else 128
    return "512" if mb <= 128 else "1024" if mb <= 512 else "2048"


def _check_shape(raw) -> None:
    for s in raw.sections():
        p = s.split(".")
        k = s if s in ("experiment", "install", "host") else \
            "disk" if p[0] == "disk" and len(p) == 2 and p[1] else \
            "host." if p[0] == "host" and len(p) == 3 and p[1] in _BUS and p[2] else ""
        if k:
            bad = sorted(set(raw[s]) - _KEYS[k])
            if bad == ["self"] and s == "install":
                raise Bad("[install] self — no [machine] section means it (this ini has no machine of its own)")
            if bad:
                raise Bad(f"[{s}] unknown key(s) {', '.join(bad)} — it takes {', '.join(sorted(_KEYS[k]))}")
        elif p[0] == "axis" and len(p) == 2:
            if p[1] not in AXES:
                raise Bad(f"[{s}] — one of {', '.join('axis.' + a for a in AXES)}")
        elif s != "machine":
            raise Bad(f"[{s}] is not a v3 section — experiment · machine · disk.<name> · host · "
                      f"host.{{{'|'.join(_BUS)}}}.<name> · install · axis.<name>")


def _with_axis(raw, axis: str):
    """(a copy with [axis.<axis>] laid over: `<key>` over [machine], `disk.<name>` = that disk's image · the values in the
    other program's words · [(key, what the ini has, what it is there)])."""
    out = _cfg()
    out.read_dict({s: dict(raw[s]) for s in raw.sections()})
    words, differs = {}, []
    for k, v in raw[f"axis.{axis}"].items():
        old = raw[k].get("image", "blank") if k.startswith("disk.") and k in raw else raw["machine"].get(k, "its default")
        differs.append((k, old, v))
        if k.startswith("disk."):
            if k not in raw:
                raise Bad(f"[axis.{axis}] {k} — this ini has no [{k}]")
            out[k] = {"image": v}
        elif k in _AXIS_WORDS.get(axis, ()):
            words[k] = v
        else:
            if k in _DEV_SLOTS and v != old:       # another device: the options written for the ini's own one go with it
                for o in [o for o in out["machine"] if o.startswith(k + "_") and o not in raw[f"axis.{axis}"]]:
                    del out["machine"][o]
            out["machine"][k] = v
    return out, words, differs


def lower(raw: configparser.ConfigParser, slots: tuple, axis: str = "") -> configparser.ConfigParser:
    """`slots` = the drive slot keys (config.py).  `axis` = lay that [axis.*] over the machine first."""
    _check_shape(raw)
    axes = [s[5:] for s in raw.sections() if s.startswith("axis.")]
    if "machine" not in raw:
        if raw.get("install", "boot", fallback="").strip().lower() != "manager":
            raise Bad("no [machine] section (only an ini that boots the Manager — [install] boot = manager — has none)")
        extra = [s for s in raw.sections() if s.startswith(("disk.", "axis."))]
        if extra:
            raise Bad(f"[{extra[0]}] without a [machine]")
    words, differs = {}, []
    if axis and axis in axes:
        raw, words, differs = _with_axis(raw, axis)
    elif not axis:
        for a in axes:                    # a mistake in one shows up whatever runs the ini
            lower(raw, slots, a)

    out = _cfg()
    ex = dict(raw["experiment"])
    picker = ex.pop("picker", "").split()
    out["experiment"] = ex
    if "install" in raw:
        out["install"] = dict(raw["install"])
    out["host"] = {}
    out[BOOT] = {"build": "synthesize", "os_adapter": INST}

    disks = {s[5:]: dict(raw[s]) for s in raw.sections() if s.startswith("disk.")}
    if "machine" in raw:
        m = {k: v.strip() for k, v in raw["machine"].items()}
    else:                                 # the Manager alone: a machine nothing starts, which the inside form needs
        out["install"]["self"] = "no"
        m = {"ram_mb": "64", "priority": "0x80", "primary_master": "hdd c"}
        disks = {"c": {"size_mb": "512"}}
    for n in disks:
        out[f"IMG.{n}"] = {}              # their place in the file, before the assets
    used = set()

    def attach(kind: str, name: str, **extra) -> str:
        """The section that attaches asset `name` as a baked disk."""
        for b in _BUS.values():
            if f"{b}.{name}" in out:
                return f"{b}.{name}"
        out[f"{kind}.{name}"] = {"disk": name, **extra}
        return f"{kind}.{name}"

    def add_host(s: str) -> None:
        bus, n = s.split(".")[1:]
        f, where = raw[s], f"[{s}]"
        if ("image" in f) == ("device" in f):
            raise Bad(f"{where} takes one of image · device")
        sec = f"{_BUS[bus]}.{n}"
        if "device" in f:
            d = {"backing": "passthrough", "device": f["device"].strip()}
        else:
            img = f["image"].strip()
            a = _asset(img, where)
            if a and not a[1]:
                if n != a[0]:
                    raise Bad(f"{where} image = {img} — name it [host.{bus}.{a[0]}]")
                d = {"disk": n}
            else:
                d = {"backing": "file", "image": f"{assets.LIB_DIR}/{a[0]}{a[1]}" if a else img}
        if sec in out:
            raise Bad(f"{where}: {n} is there twice")
        out[sec] = d
        host[n] = sec

    host: dict = {}
    host_secs = {s.split(".")[2]: s for s in raw.sections() if s.startswith("host.")}
    if len(host_secs) != sum(s.startswith("host.") for s in raw.sections()):
        raise Bad("two [host.*] disks have the same name")

    def host_ref(n: str, where: str) -> str:
        if n not in host_secs:
            raise Bad(f"{where}: no [host.<bus>.{n}] in this ini")
        if n not in host:
            add_host(host_secs[n])
        return host[n]

    for name in picker:
        name = name.rstrip(":")
        if name not in assets.names() or assets.kind(name) != "media":
            raise Bad(f"[experiment] picker = {name} — not an asset to choose discs from (tools/assets.py)")
        attach("AHCI", name)
    inst = {}
    for k, v in m.items():
        where = f"[machine] {k} = {v}"
        for suf in ("_target", "_media"):
            if k.endswith(suf) and k[:-len(suf)] in slots:
                raise Bad(f"{where} — v3 writes it after the kind: `{k[:-len(suf)]} = <kind> <what is in it>`")
        kind, _, what = v.partition(" ")
        what = what.strip()
        inst[k] = v
        if k not in slots or not what:
            continue
        inst[k] = kind
        whole = kind.lower() in ("hdd", "storage")
        if whole and what in disks:
            if what in used:
                raise Bad(f"{where}: disk {what} is in another slot already")
            used.add(what)
            f, w = disks[what], f"[disk.{what}]"
            a = _asset(f.get("image", ""), w) if f.get("image") else None
            if a and not a[1]:
                if assets.kind(a[0]) != "guest":
                    raise Bad(f"{w}: asset «{a[0]}» is not a disk for a guest (kind = guest)")
                out.remove_section(f"IMG.{what}")
                inst[k + "_target"] = attach("USB", a[0], **({"state": f["state"]} if "state" in f else {}))
            else:
                if "state" in f:
                    raise Bad(f"{w} state — only with `image = <asset>:`")
                if a:
                    f = {**f, "image": f"{assets.LIB_DIR}/{a[0]}{a[1]}"}
                out[f"IMG.{what}"] = f
                inst[k + "_target"] = f"IMG.{what}"
            continue
        if what.startswith("host:"):
            n, colon, path = what[5:].partition(":")
            sec = host_ref(n, where)
            if whole == bool(colon):
                raise Bad(f"{where} — a whole disk is `hdd host:<name>`, a file in one `cd host:<name>:/path`")
            inst[k + ("_media" if colon else "_target")] = f"{sec}:{path}" if colon else sec
            continue
        if what.startswith("meta:") and not whole:
            inst[k + "_media"] = what
            continue
        a = _asset(what, where)
        if not a:
            raise Bad(f"{where}: `{what}` is not a [disk.*] of this ini, an asset (`name:` · `name:/path`), "
                      "`host:<name>` or `meta:/<file>`")
        name, path = a
        if whole and not path:
            if assets.kind(name) == "media":
                raise Bad(f"{where}: asset «{name}» is files to choose discs from, not a disk for a guest")
            inst[k + "_target"] = attach("USB", name)
        elif whole:                       # a disk image that is a file of the asset
            out[f"USB.{k}"] = {"backing": "file", "image": f"{assets.LIB_DIR}/{name}{path}"}
            inst[k + "_target"] = f"USB.{k}"
        elif path:
            if assets.kind(name) != "media":
                raise Bad(f"{where}: asset «{name}» is a disk (kind = {assets.kind(name)}), no files to take from it")
            inst[k + "_media"] = f"{attach('AHCI', name)}:{path}"
        else:
            raise Bad(f"{where}: which file of it? `{kind} {name}:/path`")
    idle = sorted(set(disks) - used)
    if idle:
        raise Bad(f"[disk.{idle[0]}] is in no slot")
    for n in host_secs:
        host_ref(n, "")
    for k, v in _DEFAULTS.items():
        inst.setdefault(k, v)
    h = raw["host"] if "host" in raw else {}
    out["host"] = {"ram_mb": h.get("ram_mb", _host_ram(inst.get("ram_mb", ""))), "smp": h.get("smp", "4")}
    out[INST] = inst
    out.v3_scene, out.v3_words, out.v3_differs = sorted(host_secs), words, differs
    return out


def say(msg: str) -> str:
    """A message of the inside form in the words of the v3 file."""
    return (msg.replace("v2 config error: ", "").replace(f"v2 [{INST}]", "[machine]").replace(f"[{INST}]", "[machine]")
            .replace("[IMG.", "[disk.").replace("= IMG.", "= disk."))
