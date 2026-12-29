"""tools/ini_axes.py — the guest PC of an ini (config.py resolve) in the words of the other emulators we compare with.

A device the other emulator does not have is refused (Cannot) — never swapped for a similar one.  The ini says what to use
there instead: [axis.<name>] (docs/oracle/DESIGN-EXPERIMENT-INI.md).  What NO ini can change is in ALWAYS.
How an emulator is run (cache, irqchip, firmware, cores) is not the guest PC — that stays in the runner.
"""
import os

ALWAYS = {
    "qemu": "board i440fx + PIIX3 · no MPU-401 / MIDI synthesizer · no printer",
    "bochs": "board i440fx + PIIX3 · CPU at 50 MIPS",
    "86box": "",
    "dosbox": "no BIOS or chipset of the ini: DOSBox's own PC",
    "dosbox-x": "no BIOS or chipset of the ini: DOSBox-X's own PC",
}
# video device of tools/devspec.py → its name there
VIDEO = {
    "qemu": {"cirrus_gd5446": ["-vga", "cirrus"], "std": ["-vga", "std"], "vmware_svga": ["-vga", "vmware"],
             "virtio_vga": ["-vga", "virtio"], "bochs_display": ["-vga", "none", "-device", "bochs-display"]},
    "bochs": {"cirrus_gd5446": "cirrus"},
    "86box": {"s3_virge_dx": "virge_dx_pci",                    # default BIOS virge375_pci = our embedded 86c375_1.bin
              "s3_trio64": "s3_trio64_pci",                     # plain 86c764 (86c764x1.bin): no streams / overlay
              "cirrus_gd5446": "cl_gd5446_migrated_pci",
              "vga": "vga",                                     # IBM VGA (ISA) — the 486 board's card
              "s3_trio64_vlb": "s3_trio64_vlb",                 # Phoenix BIOS
              "cirrus_gd5428_vlb": "cl_gd5428_migrated_vlb",    # Generic BIOS vlbusjapan.BIN · 2 MB
              "voodoo3_2k_pci": "voodoo3_2k_pci"},              # ROM 2k11sd · 16 MB SDRAM
    "dosbox": {"s3_trio64": "svga_s3"},
    "dosbox-x": {"s3_trio64": "svga_s3trio64"},
}
_ON = ("on", "yes", "true", "1")
_FLOPPY = {n * 1024 for n in (160, 180, 320, 360, 720, 1200, 1440, 2880)}


class Cannot(SystemExit):
    pass


def _dev(r, slot: str) -> tuple:
    d = r["devices"].get(slot) or {"device": "none", "options": {}}
    return d["device"], d["options"]


def _no(axis: str, key: str, val: str) -> None:
    raise Cannot(f"{r_name(axis)} has no `{key} = {val}` — say what to use there: [axis.{axis}] {key} = …")


def r_name(axis: str) -> str:
    return {"qemu": "QEMU", "bochs": "Bochs", "86box": "86Box", "dosbox": "DOSBox Staging", "dosbox-x": "DOSBox-X"}[axis]


def common(r, axis: str) -> None:
    """What stops any of them."""
    if r["host"]["scene"]:
        raise Cannot(f"this ini is about the host's own disks ([host.*] {' '.join(r['host']['scene'])}) — "
                     f"{r_name(axis)} cannot run it, only our app can")
    if not r["own_machine"]:
        raise Cannot("it has no machine of its own ([install])")


def video(r, axis: str):
    v = _dev(r, "video")[0]
    if v not in VIDEO[axis]:
        _no(axis, "video", v)
    return VIDEO[axis][v]


def _pc(r, axis: str) -> None:
    """The cards beside the first one, and ROMs only our app and 86Box take."""
    m = r["machine"]
    for s in ("video2", "addon3d"):
        if _dev(r, s)[0] != "none":
            _no(axis, s, _dev(r, s)[0])
    if m.get("system_bios", "").lower() in ("real", "rom") or m.get("machine", "").lower() == "p65up5":
        raise Cannot(f"{r_name(axis)} has no Award BIOS of the ini (system_bios = real) — run the SeaBIOS one of the pair")
    if _dev(r, "video")[1].get("bios") == "real":
        _no(axis, "video_bios", "real")
    if m.get("machine", "").lower() in ("486vlb", "vli486sv2g"):
        _no(axis, "machine", m["machine"])


def _sound(r, axis: str) -> list:
    return [(s, *_dev(r, s)) for s in ("sound1", "sound2", "sound3", "sound4") if _dev(r, s)[0] != "none"]


# ---- QEMU ------------------------------------------------------------- #

def qemu_machine(r, audio: str = "pa") -> list:
    """RAM · cards · sound · network, as arguments.  The runner adds -accel · -machine pc · -cpu."""
    common(r, "qemu")
    _pc(r, "qemu")
    out = ["-m", r["machine"]["ram_mb"], *video(r, "qemu"), "-audiodev", f"{audio},id=snd"]
    dev = lambda s: out.extend(["-device", s])
    for slot, d, o in _sound(r, "qemu"):
        if d == "sb16":
            irq = "5" if o.get("irq", "auto") == "auto" else o["irq"]
            extra = "".join(f",{q}={p}{o[k]}" for q, k, p, dflt in
                            (("iobase", "base", "0x", "220"), ("dma", "dma", "", "1"), ("dma16", "dma16", "", "5"))
                            if o.get(k, dflt) != dflt)
            dev(f"sb16,irq={irq}{extra},audiodev=snd")
            if o.get("adlib") == "on":
                dev("adlib,audiodev=snd")
        elif d in ("adlib", "gus"):
            dev(f"{d},audiodev=snd")
        else:
            _no("qemu", slot, d)
    a = r["machine"].get("onboard_audio", "off").lower()
    if a == "ac97":
        dev("AC97,audiodev=snd")
    elif a in _ON:
        raise Cannot("QEMU has no CT5880 (`onboard_audio = on`; its ES1370 is another chip) — [axis.qemu] onboard_audio = ac97 | off")
    for slot in ("nic1", "nic2"):
        n = _dev(r, slot)[0]
        if n == "none":
            continue
        q = {"ne2000": "ne2k_pci", "ne2k": "ne2k_isa", "virtio_net": "virtio-net-pci"}.get(n) or _no("qemu", slot, n)
        out += ["-netdev", f"user,id={slot}"]
        dev(f"{q},netdev={slot}")
    if "-netdev" not in out:
        out += ["-nic", "none"]
    return out


_IDE = {"primary_master": ("ide.0", 0), "primary_slave": ("ide.0", 1),
        "secondary_master": ("ide.1", 0), "secondary_slave": ("ide.1", 1)}


def medium(axis: str, slot: str, d: dict) -> str:
    """The real file of what is in a CD or floppy drive ("" = empty)."""
    c = d["content"]
    if not c:
        return ""
    if "file" not in c or "inside" in c:
        raise Cannot(f"`{slot}`: {r_name(axis)} opens files of this computer — {c.get('meta') and 'meta:' + c['meta'] or c.get('inside')} is inside something of ours")
    f = c["file"]
    if d["kind"] == "cd" and not f.lower().endswith((".iso", ".img")):
        raise Cannot(f"`{slot}`: {r_name(axis)} opens only plain .iso images, not {os.path.basename(f)}")
    if d["kind"] != "cd" and os.path.exists(f) and os.path.getsize(f) not in _FLOPPY:
        raise Cannot(f"`{slot}`: {os.path.basename(f)} is not a plain floppy image — {r_name(axis)} opens only those")
    return f


def _disk_file(r, axis: str, slot: str, d: dict) -> str:
    c = d["content"]
    if not c:
        raise Cannot(f"`{slot} = hdd` has no disk")
    if "disk" in c:
        return r["disks"][c["disk"]]["flat"]
    if "file" in c:
        return c["file"]
    if r["assets"][c["asset"]]["state"]:
        raise Cannot(f"`{slot}`: asset {c['asset']} with a saved state — only our app and 86Box attach it")
    return r["assets"][c["asset"]]["image"]


def qemu_drives(r, own_disks: bool, cd_default: bool) -> list:
    """The drives.  own_disks = the runner attaches its copies of the [disk.*] itself (`-drive if=none,id=<name>`): only the
    -device part is made here, and the first is the boot disk."""
    out, booted = [], False
    for slot, d in r["drives"].items():
        what = d["content"] or {}
        if slot in ("floppy_a", "floppy_b"):
            f = medium("qemu", slot, d)
            if f:
                out += ["-drive", f"format=raw,file={_q(f)},if=floppy,index={int(slot == 'floppy_b')},snapshot=on"]
            continue
        blk = slot.startswith("virtio_blk")
        if slot not in _IDE and not blk:
            raise Cannot(f"`{slot}` is not translated for QEMU yet")
        bus = f"addr=0x{2 + int(slot[-1]):x}" if blk else "bus=%s,unit=%d" % _IDE[slot]
        if d["kind"] == "cd":
            f = medium("qemu", slot, d)
            if f:
                out += ["-drive", f"format=raw,file={_q(f)},if=none,id={slot},media=cdrom,readonly=on"]
            out += ["-device", "ide-cd," + (f"drive={slot}," if f else "") + bus]
            continue
        name = what.get("disk", slot)
        if not (own_disks and "disk" in what):      # snapshot=on: the master, its cache and the baked assets stay as they are
            out += ["-drive", f"format=raw,file={_q(_disk_file(r, 'qemu', slot, d))},if=none,id={name},media=disk,snapshot=on"]
        boot = ",bootindex=0" if own_disks and not booted else ""
        booted = True
        out += ["-device", f"virtio-blk-pci,drive={name},{bus}{boot}" if blk else f"ide-hd,drive={name},{bus}{boot}"]
    if cd_default and "secondary_master" not in r["drives"]:
        out += ["-device", "ide-cd,bus=ide.1,unit=0"]      # our machine has an empty CD drive there when the ini is silent
    return out


def _q(p: str) -> str:
    return p.replace(",", ",,")


# ---- Bochs ------------------------------------------------------------ #

def bochs_drives(r) -> list:
    """bochsrc lines.  The C: image is brun.sh's (it needs the geometry)."""
    common(r, "bochs")
    _pc(r, "bochs")
    video(r, "bochs")
    for slot, d, _o in _sound(r, "bochs"):
        if d != "sb16":
            _no("bochs", slot, d)
    if _dev(r, "nic1")[0] not in ("none", "ne2000"):
        _no("bochs", "nic1", _dev(r, "nic1")[0])
    ata = {"primary_master": "ata0-master", "primary_slave": "ata0-slave",
           "secondary_master": "ata1-master", "secondary_slave": "ata1-slave"}
    fdd = {"5.25": "1_2", "3.5_hd": "1_44", "3.5_ed": "2_88"}
    out = []
    for slot, d in r["drives"].items():
        if slot in fdd_slots:
            f = medium("bochs", slot, d)
            x = "floppy" + slot[-1]
            out.append(f"{x}: type=auto, image={f}, status=inserted" if f else f"{x}: type={fdd[d['kind']]}")
        elif slot not in ata:
            raise Cannot(f"Bochs has no `{slot}`")
        elif d["kind"] == "cd":
            f = medium("bochs", slot, d)
            out.append(f"{ata[slot]}: type=cdrom, path={f or '/dev/null'}, status={'inserted' if f else 'ejected'}")
        elif slot != "primary_master":              # volatile: Bochs' writes stay off the shared image
            out.append(f"{ata[slot]}: type=disk, path={_disk_file(r, 'bochs', slot, d)}, mode=volatile")
    if "secondary_master" not in r["drives"]:
        out.append("ata1-master: type=cdrom, path=/dev/null, status=ejected")
    return out


fdd_slots = ("floppy_a", "floppy_b")


# ---- 86Box · DOSBox ---------------------------------------------------- #

def box86_card(r) -> str:
    common(r, "86box")
    if r["machine"].get("machine", "").lower() == "i845":
        _no("86box", "machine", "i845")
    return video(r, "86box")


def dosbox(r, axis: str) -> dict:
    """The machine lines of a DOSBox configuration."""
    common(r, axis)
    _pc(r, axis)
    if r["machine"].get("machine", "").lower() == "i845":
        _no(axis, "machine", "i845")
    for slot, d, _o in _sound(r, axis):
        if d != "sb16":
            _no(axis, slot, d)
    if _dev(r, "nic1")[0] != "none":
        _no(axis, "nic1", _dev(r, "nic1")[0])
    return {"machine": video(r, axis), "memsize": r["machine"]["ram_mb"]}


def runs_on(r, axis: str) -> list:
    """Nothing when `axis` can run the ini, else Cannot.  → what differs there from the ini, one line each."""
    if axis == "box":                               # our app in a window on Linux / Windows
        if r["host"]["scene"]:
            raise Cannot(f"this ini is about the host's own disks ([host.*] {' '.join(r['host']['scene'])}) — in a box they "
                         "are this computer's real ones; run it with make new · tools/prun.sh")
        return []
    if axis == "qemu":
        qemu_machine(r)
        qemu_drives(r, False, True)
    elif axis == "bochs":
        bochs_drives(r)
    elif axis == "86box":
        box86_card(r)
    else:
        dosbox(r, axis)
    return [f"{k} = {new}   (ini: {old})" for k, old, new in r["differs"]] + ([f"always: {ALWAYS[axis]}"] if ALWAYS[axis] else [])
