#!/usr/bin/env python3
"""
tools/migrate-device-keys.py — rewrite experiment inis from the flat device keys
(video_card · sb16_enabled · sb_* · gus_* · voodoo* · midi_* · nic_* · mpu401_* …)
to the slot keys of tools/devspec.py (docs/host/DESIGN-SETUP-LAYOUT.md §2).

    tools/migrate-device-keys.py [--check] <ini>...

In place.  Only keys the ini already names are written (an absent key still
means the product default), so a migrated ini says exactly what it said before.
Inline comments on a replaced line move to a comment line above the new block.
`--check` writes nothing and exits 1 if any file would change.

The mapping is the old setup_cfg.c parser's meaning, not its spelling:
  · sb16_enabled = off + adlib_enabled (default on) = the stand-alone AdLib card
  · mpu401_enabled = off = base401 none · the Pro has no MPU-401 / dma16, only it has dspver
  · midi_synth = off = midi_out none
  · video_bios on the std card was ignored (warned) — dropped
"""
import re
import sys

ON = ("on", "true", "1", "yes", "enabled")

OLD_KEYS = {
    "video_card", "video_bios",
    "voodoo", "voodoo_fb", "voodoo_tex", "voodoo_threads", "voodoo_sli",
    "sb16_enabled", "adlib_enabled", "mpu401_enabled", "mpu401_base",
    "sb_model", "sb_base", "sb_irq", "sb_dma", "sb_dma16", "sb_dsp", "sb_opl",
    "emu_base", "emu_ram",
    "gus_enabled", "gus_model", "gus_base", "gus_irq", "gus_dma", "gus_ram",
    "midi_synth", "midi_model",
    "nic_enabled", "nic_backend", "ipx_tunnel", "nic_mac",
}

VIDEO = {"cirrus": "cirrus_gd5446", "cirrus_gd5446": "cirrus_gd5446",
         "s3_virge": "s3_virge_dx", "s3": "s3_virge_dx", "virge_dx": "s3_virge_dx",
         "s3_trio64": "s3_trio64", "trio64": "s3_trio64",
         "std": "std", "vbe": "std", "bochs": "std"}
VBIOS = {"open": "open", "seavgabios": "open", "real": "real", "rom": "real"}
SBMODEL = {"sb16": "sb16", "sbpro2": "sbprov2", "awe32": "sbawe32", "awe64": "sbawe64"}
MIDI = {"gm": "fluidsynth"}

KEY_RE = re.compile(r"^(\s*)([A-Za-z0-9_]+)(\s*)=(\s*)(.*)$")


def split_comment(v: str):
    m = re.match(r"^(.*?)(\s*;.*)?$", v)
    return m.group(1).strip(), (m.group(2) or "").strip()


def onoff(v: str) -> bool:
    return v.strip().lower() in ON


def migrate_section(kv: dict, where: str) -> list:
    """kv: old key → value (no comment).  Returns [(new_key, value)] in slot order."""
    out = []
    g = lambda k, d=None: kv.get(k, d)  # noqa: E731

    # video
    card = None
    if "video_card" in kv:
        v = g("video_card").lower()
        if v not in VIDEO:
            raise SystemExit(f"{where}: video_card = {v}: unknown")
        card = VIDEO[v]
        out.append(("video", card))
    if "video_bios" in kv:
        b = VBIOS.get(g("video_bios").lower())
        if b is None:
            raise SystemExit(f"{where}: video_bios = {g('video_bios')}: unknown")
        if (card or "std") != "std":
            out.append(("video_bios", b))
        elif b == "real":
            print(f"  {where}: video_bios = real on the std card was ignored by the app — dropped",
                  file=sys.stderr)

    # 3D add-on
    vd = {"v1": "voodoo1", "v2": "voodoo2", "none": "none"}.get(g("voodoo", "none").lower())
    if vd is None:
        raise SystemExit(f"{where}: voodoo = {g('voodoo')}: unknown")
    if "voodoo" in kv:
        out.append(("addon3d", vd))
    if vd != "none":
        for old, new in (("voodoo_fb", "framebuffer_memory"), ("voodoo_tex", "texture_memory"),
                         ("voodoo_threads", "render_threads")):
            if old in kv:
                out.append((f"addon3d_{new}", g(old)))
        if "voodoo_sli" in kv:
            out.append(("addon3d_sli", "on" if onoff(g("voodoo_sli")) else "off"))

    # sound — the sb16.c module first, then the GUS
    sound = []      # [(device, [(opt, val)])]
    sb_keys = ("sb16_enabled", "adlib_enabled", "mpu401_enabled", "mpu401_base", "sb_model",
               "sb_base", "sb_irq", "sb_dma", "sb_dma16", "sb_dsp", "sb_opl", "emu_base", "emu_ram")
    if any(k in kv for k in sb_keys):
        sb_on = onoff(g("sb16_enabled", "on"))
        adlib = onoff(g("adlib_enabled", "on"))
        if sb_on:
            model = SBMODEL.get(g("sb_model", "sb16").lower())
            if model is None:
                raise SystemExit(f"{where}: sb_model = {g('sb_model')}: unknown")
            pro, awe = model == "sbprov2", model in ("sbawe32", "sbawe64")
            opts = []
            if "sb_base" in kv:  opts.append(("base", g("sb_base")))
            if "sb_irq" in kv:   opts.append(("irq", g("sb_irq")))
            if "sb_dma" in kv:   opts.append(("dma", g("sb_dma")))
            if "sb_dma16" in kv and not pro: opts.append(("dma16", g("sb_dma16")))
            if "sb_dsp" in kv and pro:       opts.append(("dspver", g("sb_dsp")))
            if "sb_opl" in kv:   opts.append(("opl", "on" if onoff(g("sb_opl")) else "off"))
            if "adlib_enabled" in kv: opts.append(("adlib", "on" if adlib else "off"))
            if not pro and ("mpu401_enabled" in kv or "mpu401_base" in kv):
                opts.append(("base401", g("mpu401_base", "330") if onoff(g("mpu401_enabled", "on"))
                             else "none"))
            if awe and "emu_base" in kv: opts.append(("emu_base", g("emu_base")))
            if awe and "emu_ram" in kv:  opts.append(("onboard_ram", g("emu_ram")))
            dropped = ([k for k in ("sb_dma16",) if k in kv and pro] +
                       [k for k in ("sb_dsp",) if k in kv and not pro] +
                       [k for k in ("emu_base", "emu_ram") if k in kv and not awe])
            for k in dropped:
                print(f"  {where}: {k} does nothing on {model} — dropped", file=sys.stderr)
            sound.append((model, opts))
        else:
            sound.append(("adlib" if adlib else "none", []))
    if onoff(g("gus_enabled", "off")):
        gm = {"classic": "gus", "v37": "gusv37"}.get(g("gus_model", "classic").lower())
        if gm is None:
            raise SystemExit(f"{where}: gus_model = {g('gus_model')}: unknown")
        opts = [(o, g(k)) for k, o in (("gus_base", "base"), ("gus_irq", "irq"),
                                       ("gus_dma", "dma"), ("gus_ram", "gus_ram")) if k in kv]
        sound.append((gm, opts))
    elif any(k in kv for k in ("gus_model", "gus_base", "gus_irq", "gus_dma", "gus_ram")):
        print(f"  {where}: gus_* without gus_enabled = on did nothing — dropped", file=sys.stderr)
    # The SB module keeps sound1 (where it always was); a "none" SB entry still
    # occupies sound1 so the GUS lands where it would on its own.  An ini with no
    # SB key at all keeps the DEFAULT SB16 in sound1 — the GUS goes after it.
    n = 1 if any(k in kv for k in sb_keys) else 2
    for dev, opts in sound:
        if dev == "none" and n == 1 and len(sound) > 1:
            out.append(("sound1", "none"))
            n += 1
            continue
        out.append((f"sound{n}", dev))
        out += [(f"sound{n}_{o}", v) for o, v in opts]
        n += 1

    # MIDI out
    if "midi_synth" in kv or "midi_model" in kv:
        if not onoff(g("midi_synth", "on")):
            out.append(("midi_out", "none"))
        else:
            m = g("midi_model", "gm").lower()
            out.append(("midi_out", MIDI.get(m, m)))

    # NIC
    if any(k in kv for k in ("nic_enabled", "nic_backend", "ipx_tunnel", "nic_mac")):
        nic = onoff(g("nic_enabled", "on"))
        if "nic_enabled" in kv:
            out.append(("nic1", "ne2000" if nic else "none"))
        if nic:
            for old, new in (("nic_backend", "backend"), ("ipx_tunnel", "ipx_tunnel"), ("nic_mac", "mac")):
                if old in kv:
                    out.append((f"nic1_{new}", g(old)))
    return out


def migrate_text(text: str, path: str) -> str:
    lines = text.split("\n")
    # section spans
    spans, cur = [], None
    for i, ln in enumerate(lines):
        if re.match(r"^\s*\[.*\]\s*$", ln):
            cur = [ln.strip(), i + 1, len(lines)]
            if spans:
                spans[-1][2] = i
            spans.append(cur)
    if spans:
        spans[-1][2] = len(lines)
    edits = {}      # line index → replacement lines (None = delete)
    for name, a, b in spans:
        kv, first, comments, width = {}, None, [], 0
        for i in range(a, b):
            m = KEY_RE.match(lines[i])
            if not m or m.group(2) not in OLD_KEYS:
                continue
            val, com = split_comment(m.group(5))
            kv[m.group(2)] = val
            if com:
                comments.append(f"{m.group(1)}{com}")
            if first is None:
                first = i
                width = len(m.group(1) + m.group(2) + m.group(3))
            edits[i] = None
        if first is None:
            continue
        new = migrate_section(kv, f"{path} {name}")
        indent = KEY_RE.match(lines[first]).group(1)
        block = comments + [f"{indent}{k.ljust(max(width - len(indent), len(k) + 1))}= {v}"
                            for k, v in new]
        edits[first] = block
    if not edits:
        return text
    out = []
    for i, ln in enumerate(lines):
        if i in edits:
            if edits[i]:
                out += edits[i]
        else:
            out.append(ln)
    return "\n".join(out)


def main(argv):
    check = "--check" in argv
    paths = [a for a in argv if a != "--check"]
    changed = 0
    for p in paths:
        text = open(p, encoding="utf-8").read()
        new = migrate_text(text, p)
        if new != text:
            changed += 1
            if not check:
                open(p, "w", encoding="utf-8").write(new)
    print(f"migrate-device-keys: {changed} of {len(paths)} file(s) {'would change' if check else 'changed'}",
          file=sys.stderr)
    return 1 if (check and changed) else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
