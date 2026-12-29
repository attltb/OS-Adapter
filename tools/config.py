#!/usr/bin/env python3
"""
tools/config.py — experiments/*.ini 로더 (스키마 v3 — docs/oracle/DESIGN-EXPERIMENT-INI.md).

단일 진실 원본에서 Makefile·qrun.sh·OS Adapter 빌드가 공통 값을 읽는다.
ini 는 `[experiment] schema = v3` 이어야 한다.  읽자마자 ini_v3.py 가 «안쪽 꼴» 로 내리고 ([machine] → [NVME.boot.main] ·
[disk.c] → [IMG.c] · 자산 → [AHCI.x] · [USB.x] — 표는 ini_v3.py 머리말) 아래 코드는 모두 그 꼴을 다룬다.  `get` 의 키도 안쪽 이름이다.
코드의 `_v2_` 는 이 안쪽 꼴을 뜻한다 (ini 파일의 v2 형식은 2026-12-29 에 없앴다).

사용 (맨 앞에 `--axis <qemu|86box|bochs|dosbox|dosbox-x>` = 그 축의 `[axis.*]` 를 얹은 ini 로 읽는다):
    tools/config.py get <path> <key>
        예) tools/config.py get experiments/ini/freedos/default.ini host.ram_mb

    tools/config.py dump-make <path>
        Makefile 변수 할당 형식으로 모든 스칼라 출력.

    tools/config.py dump-header <path>
        OS Adapter C 헤더(#define) 형식으로 컴파일타임 파라미터 출력.
        target 인스턴스의 키는 CFG_GUEST_* 별칭으로도 emit (fw_cfg.c 등
        .efi-side consumer 가 ini path 와 분리되도록).

    tools/config.py qemu-devices <path> --side {our|native}
        호스트 디스크를 우리 측 QEMU 또는 native QEMU 베이스라인 옵션
        으로 변환.  native 측은 게스트 PC 전체 (디스크 · RAM · 카드 · 소리 ·
        네트워크 — ini_axes.py).

    tools/config.py bochs-devices <path>
        호스트 디스크를 bochsrc 지시어로 변환.  Bochs 는 native 와 동등
        — 게스트 view 미러.

    tools/config.py topology-ini <path>
        target 인스턴스의 평탄 토폴로지 키 (`primary_slave` / `floppy_a`
        등) 를 /TOPOLOGY.INI 본문 ([hdd.N] / [cd.N] / [fdd.a]) 으로 변환.
        FDD form-factor (`5.25` / `3.5_hd` / `3.5_ed`) → CMOS 캐노니컬
        (`1.2M` / `1.44M` / `2.88M`) 변환 포함.

    tools/config.py lib-copies <path>
        실행마다 덧씌우기(§lib-cow, 예전엔 사본)를 줄 라이브러리 디스크(kind = guest)의 image 경로 — run-lib-disks.sh.
        kind = media 디스크는 원본 그대로 붙는다.

    tools/config.py lib-states <path>
        `<library image> <state .osad>` — kind = guest 라이브러리 디스크 중 저장된 상태가 있는 것
        (§master-delta, run-lib-disks.sh 가 덧씌우기를 그 델타로 미리 채운다).

    tools/config.py build-deps <path> [--folders]
        `disk = <이름>` 인 디스크 섹션(라이브러리 디스크)의 image 경로를 한 줄씩 덤프 —
        make 가 실행 전에 굽는 것들 (tools/disks/build-disk.sh).

    tools/config.py kvm-host-disks <path> [--folders]  ·  folder-volumes <path>
        실행에 붙일 호스트 디스크 목록 (KVM_HOST_DISKS).  --folders = Picker 전용 자산 (kind = media) 은
        빼고, 그것들은 folder-volumes 가 원본 폴더로 낸다 (OSA_FOLDER_VOLUMES · 구운 이미지 필요 없음) —
        prun · make new · wnew · wbox.  build-deps --folders 도 같은 뜻.

    tools/config.py runs-on <축|box> <path>
        그 축이 못 돌면 까닭을 말하고 1 · 돌면 거기서 ini 와 다른 점을 한 줄씩.

    tools/config.py qemu-machine <path> [오디오]  ·  dosbox-machine <dosbox|dosbox-x> <path>  ·  86box-card <path>  ·  machine <path> <key>
        벤치 · 86run 이 쓰는 게스트 PC: QEMU 인자 (디스크 파일은 실행기가 `-drive if=none,id=<이름>` 으로) · DOSBox 설정 줄 ·
        86Box 카드 이름 · 값 하나 (기본값을 채운 것).

    tools/config.py check <path>
        이 컴퓨터에서 어느 축이 돌 수 있나, 무엇이 없고 어떻게 구하나.

    tools/config.py resolve <path>
        게스트 PC 를 이 컴퓨터의 실제 파일로 푼 JSON (docs/oracle/DESIGN-EXPERIMENT-INI.md §푸는 코드 하나).

    tools/config.py instance-target <path>
        .efi 디스크 섹션 이름 + target 인스턴스 sub-section 이름을 두 줄로
        덤프.  베이스라인 derivation 진입점.

    tools/config.py guest-images <path>
        게스트 디스크 이미지(`[IMG.<이름>]`)마다 한 줄:
        `<파일 이름>\t<image 원본 | ->\t<size_mb | ->\t<blank_style>` —
        tools/run-guest-images.sh 가 $OSA_POOL 에 실행 사본을 만든다
        (docs/platform/DESIGN-GUEST-DISK.md).

    tools/config.py c-image-name <path> · c-image-source <path>
        게스트 C: (`primary_master_target = IMG.x`) 의 실행 사본 파일 이름 (C.IMG) · 원본 (image =).

    tools/config.py img-prep <path>
        대조 축(QEMU native · Bochs · 86Box)이 C: 등 게스트 이미지로 쓸 평평한 raw 를
        준비한다 (.osad 는 build/osad-cache 로 펼침 · 빈 디스크는 build/native-blank-*).

    tools/config.py devices <path>
        target 인스턴스의 장치 슬롯 전부를 기본값까지 채워 `<slot> = <device>` ·
        `<slot>_<option> = <value>` 로 덤프 (tools/devspec.py).  86run.sh 등 다른 축이
        이걸 번역한다 — 기본값을 각자 다시 유도하지 않게.

    tools/config.py setup-ini <path>
        target 인스턴스의 SETUP.INI 본문을 setup_cfg.c 가 파싱하는 multi-
        section 포맷 ([system] / [storage] / [audio] / ...) 으로 덤프.

"""

import configparser
import json
import os
import re
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import assets   # noqa: E402  — the library assets: folder, volume number, how to get them
import ini_axes  # noqa: E402  — the guest PC in the words of the other emulators
import ini_v3   # noqa: E402  — the v3 form of an ini
import devspec  # noqa: E402  — device slots / options catalog (docs/host/DESIGN-SETUP-LAYOUT.md §2)


# Host-disk KIND prefixes — first segment of every disk section `[KIND.label]`.
#   USB  — attach to xHCI bus as USB Mass Storage.
#   IDE  — attach to PIIX3 IDE channel (host-side primary_slave; guest-side
#          slot decided by the instance's topology keys).
#   NVME — attach as a PCI NVMe controller (one controller per drive).
#   AHCI — attach as a PCI AHCI controller + ide-hd (one per drive).
_DEVICE_HEADS = {"USB", "IDE", "NVME", "AHCI", "IMG"}

# `[IMG.<이름>]` — a guest disk IMAGE FILE (docs/platform/DESIGN-GUEST-DISK.md).  Not a
# host disk: it never goes to KVM_HOST_DISKS; the run copy lives in $OSA_POOL as
# <이름 대문자>.IMG and the VMM opens it from a topology `image =` line.  Keys:
#   image       = <master .osad | .img>     (installed disk) — or —
#   size_mb     = <N>                        (blank disk)
#   blank_style = partitioned (default) | raw
_IMG_HEAD = "IMG"
_IMG_KEYS = frozenset({"image", "size_mb", "blank_style"})


def _img_file_name(sec: str) -> str:
    """`IMG.c` → `C.IMG` — the run copy's name in $OSA_POOL."""
    return sec.split(".", 1)[1].upper() + ".IMG"


def _img_baseline_path(cfg, sec: str) -> str:
    """A flat raw image with this IMG disk's starting content, for the oracle axes
    (QEMU native · Bochs · 86Box) — named WITHOUT doing any work, because the
    Makefile asks at parse time.  `img-prep` makes the files."""
    f = cfg[sec]
    src = f.get("image", "").strip()
    if src:
        if src.endswith(".osad"):
            import osad   # tools/osad.py — same directory
            if not os.path.exists(src):
                return os.path.abspath(src) + ".missing"     # named only; img-prep will fail loudly
            return str(osad.CACHE / (osad.read_header(src)["self_sha"].hex()[:16] + ".img"))
        return os.path.abspath(src)
    size = f.get("size_mb", "").strip()
    raw = f.get("blank_style", "").strip().lower() == "raw"
    return os.path.abspath(f"build/native-blank-{size}{'-raw' if raw else ''}.img")


_axis = ""          # --axis: read a v3 ini with that [axis.*] laid over


def _load(path: str, axis: str = "") -> configparser.ConfigParser:
    # Semicolon and hash both begin line- and inline-comments.
    cfg = configparser.ConfigParser(
        inline_comment_prefixes=(";", "#"),
        comment_prefixes=(";", "#"),
    )
    cfg.optionxform = str  # preserve case in keys
    if not Path(path).is_file():
        print(f"config.py: file not found: {path}", file=sys.stderr)
        sys.exit(2)
    cfg.read(path)
    schema = cfg.get("experiment", "schema", fallback="").strip().lower()
    if schema != "v3":
        raise SystemExit(f"{path}: [experiment] schema = {schema or '(none)'} — an experiment ini is written in v3 "
                         "(docs/oracle/DESIGN-EXPERIMENT-INI.md)")
    try:
        cfg = ini_v3.lower(cfg, _ALL_DRIVE_SLOTS, axis or _axis)
    except ini_v3.Bad as e:
        raise SystemExit(f"{path}: {e}")
    _lib_disk_expand(cfg)
    # What a CD drive is — `<slot> = cd | dvd | writer` — is one more fact about the same slot: the readers go on asking for
    # `cd`, and the two that care (TOPOLOGY.INI · 86Box's drive) ask here.
    cfg.cd_types = {}
    for s in cfg.sections():
        for slot in (*_V2_IDE_SLOT_KEYS, *_V2_VSCSI_SLOT_KEYS):
            v = cfg[s].get(slot, "").strip().lower()
            if v in ("dvd", "writer"):
                cfg[s][slot] = "cd"
                cfg.cd_types[s, slot] = v
    return cfg


# ★Library disks (docs/platform/DESIGN-MEDIA-LIBRARY.md §만드는 규칙) — `disk = <name>` is
# experiments/lib/<name>/ baked into experiments/lib/<name>.img by tools/disks/build-disk.sh.
# Expanded HERE, once, into the backing/image pair every reader already understands, plus a
# marker build-deps lists as a launch prerequisite.  So `get <sec>.image` still answers.
LIB_DIR = assets.LIB_DIR
_LIB_DISK_MARK = "_lib_disk"


def _lib_disk_expand(cfg: configparser.ConfigParser) -> None:
    for s in cfg.sections():
        f = cfg[s]
        if "build_from_source" in f:
            raise SystemExit(
                f"v2 config error: [{s}] `build_from_source` 는 없어졌다 — 라이브러리 디스크는 "
                "`disk = <이름>` 한 줄로 붙인다 (= experiments/lib/<이름>/ 를 구운 "
                "experiments/lib/<이름>.img · 규칙은 tools/disks/<이름>/, "
                "docs/platform/DESIGN-MEDIA-LIBRARY.md).")
        # image = experiments/lib/<name>/<file> — a file of an asset kept somewhere else on this computer
        m = re.match(LIB_DIR + r"/([^/]+)/(.+)", f.get("image", "").strip())
        if m and assets.own_folder(m[1]):
            f["image"] = os.path.join(assets.folder(m[1]), m[2])
        if "disk" not in f:
            continue
        name = f["disk"].strip()
        label = s.split(".", 1)[1] if "." in s else ""
        if name != label:
            raise SystemExit(
                f"v2 config error: [{s}] disk = {name} — 섹션 이름의 꼬리와 디스크 이름이 같아야 "
                f"한다 ([{s.split('.', 1)[0]}.{name}]).  폴더 이름 = 이미지 이름 = 섹션 이름.")
        for k in ("backing", "image", "device", "build"):
            if k in f:
                raise SystemExit(
                    f"v2 config error: [{s}] `disk =` 와 `{k} =` 를 같이 쓸 수 없다 — "
                    f"`disk = {name}` 이 {LIB_DIR}/{name}.img 를 뜻한다.")
        f["backing"] = "file"
        f["image"] = f"{LIB_DIR}/{name}.img"
        f[_LIB_DISK_MARK] = name
        kind = assets.kind(name)
        f[_LIB_KIND_MARK] = kind
        # media_writes — what a guest write into an image the picker inserted from this disk does
        # (DESIGN-MEDIA-LIBRARY.md §붙이는 규칙 Ⓑ): discard (default) = a per-run overlay, the disk
        # is never written · persist = into the image on the disk itself.  Only a picker-only
        # (kind = media) disk has the choice: a guest disk is a per-run copy already.
        mw = f.get("media_writes", "").strip().lower()
        if mw and mw not in ("discard", "persist"):
            raise SystemExit(f"v2 config error: [{s}] media_writes = {mw} — discard | persist")
        if mw and kind != "media":
            raise SystemExit(
                f"v2 config error: [{s}] media_writes 는 kind = media 디스크에만 (이 디스크는 kind = "
                f"{kind} — 게스트에 붙는 디스크는 실행마다 사본이라 원본에 쓸 일이 없다).")
        f[_MEDIA_WRITES_MARK] = mw or ("discard" if kind == "media" else "")
        # state — §master-delta: the guest-written state of a kind = guest library disk, kept
        # with a promoted master as an .osad delta against a frozen copy of the library image
        # (experiments/masters/libbase/).  run-lib-disks.sh attaches that base read-only and
        # pre-fills the run's overlay from the delta instead of starting it empty.
        st = f.get("state", "").strip()
        if st and kind == "media":
            raise SystemExit(
                f"v2 config error: [{s}] state 는 kind = guest 라이브러리 디스크에만 (picker 전용 "
                "디스크는 게스트가 쓰지 않는다).")
        if st:
            f[_LIB_STATE_MARK] = st


_LIB_STATE_MARK = "_lib_state"
_LIB_KIND_MARK = "_lib_kind"
_MEDIA_WRITES_MARK = "_media_writes"


def _split_key(dotted: str) -> tuple[str, str]:
    """'section.key' or 'sec.sub.key' — split at last dot."""
    if "." not in dotted:
        print(f"config.py: key must be 'section.key', got: {dotted}",
              file=sys.stderr)
        sys.exit(2)
    section, _, key = dotted.rpartition(".")
    return section, key


def cmd_get(path: str, key: str) -> None:
    cfg = _load(path)
    section, opt = _split_key(key)
    if section == "install":
        _install_validate(cfg)      # the Makefile reads [install] only through `get`
    if section not in cfg or opt not in cfg[section]:
        return
    print(cfg[section][opt])


def _iter_all(cfg: configparser.ConfigParser):
    for section in cfg.sections():
        for opt, val in cfg[section].items():
            yield section, opt, val


def _make_var_name(section: str, opt: str) -> str:
    """CFG_{SECTION}_{OPT} — uppercase, dots replaced with underscores,
    safe for Makefile and C."""
    name = f"CFG_{section}_{opt}".upper()
    return re.sub(r"[^A-Z0-9_]", "_", name)


def cmd_dump_make(path: str) -> None:
    cfg = _load(path)
    for section, opt, val in _iter_all(cfg):
        var = _make_var_name(section, opt)
        print(f"{var} := {val.strip()}")


def _emit_define(var: str, val: str) -> None:
    v = val.strip()
    if re.fullmatch(r"-?\d+", v):
        print(f"#define {var} {v}")
    elif re.fullmatch(r"(true|false)", v, flags=re.IGNORECASE):
        print(f"#define {var} {1 if v.lower() == 'true' else 0}")
    else:
        escaped = v.replace("\\", "\\\\").replace("\"", "\\\"")
        print(f"#define {var} \"{escaped}\"")


def cmd_dump_header(path: str) -> None:
    cfg = _load(path)
    _v2_validate(cfg)
    _efi, target = _v2_find_efi_disk(cfg)
    print("/* Auto-generated from an experiments INI — DO NOT EDIT. */")
    print(f"/* Source: {path} */")
    print("#ifndef OS_ADAPTER_GENERATED_CONFIG_H")
    print("#define OS_ADAPTER_GENERATED_CONFIG_H")
    print()
    # Emit every key under its natural path name (CFG_<SECTION>_<KEY>),
    # then alias the target instance's keys as CFG_GUEST_* so .efi-side
    # consumers (e.g. src/guest/fw_cfg/fw_cfg.c uses CFG_GUEST_SMP) stay
    # decoupled from the ini's instance-section path.
    for section, opt, val in _iter_all(cfg):
        _emit_define(_make_var_name(section, opt), val)
    print()
    print("/* target-instance keys aliased as CFG_GUEST_* (.efi-side stable) */")
    for opt, val in cfg[target].items():
        alias = f"CFG_GUEST_{opt}".upper()
        alias = re.sub(r"[^A-Z0-9_]", "_", alias)
        _emit_define(alias, val)
    print()
    print("#endif /* OS_ADAPTER_GENERATED_CONFIG_H */")


# ================================================================== #
# Device-section parsing                                               #
# ================================================================== #

def _qflag(val: str) -> str:
    """Render a key=value fragment, escaping any commas in the value."""
    return val.replace(",", ",,")


# AHCI controller port allocator — shared between v2 emit helpers.  First
# section to allocate also triggers `-device ahci,id=ahci0` emission;
# subsequent sections use port 1, 2, ... on the same controller.
_ahci_port_state = {"next": 0}

def _ahci_port_alloc() -> int:
    p = _ahci_port_state["next"]
    _ahci_port_state["next"] = p + 1
    return p


def _flag(s: str) -> bool:
    return s.strip().lower() in ("true", "1", "yes")


# ================================================================== #
# Subcommand impls                                                     #
# ================================================================== #

def cmd_qemu_devices(path: str, side: str) -> None:
    if side not in ("our", "native"):
        print(f"config.py: --side must be 'our' or 'native', got {side}",
              file=sys.stderr)
        sys.exit(2)
    if side == "native":
        r = resolve(path, "qemu")
        print("\n".join(ini_axes.qemu_drives(r, False, True) + ini_axes.qemu_machine(r)))
        return
    # Our side: host attaches each non-.efi disk as-is; the .efi app
    # auto-mounts based on content type + SETUP toggles at runtime.
    cfg = _load(path)
    _v2_validate(cfg)
    efi_disk, _target = _v2_find_efi_disk(cfg)
    for sec, kind, label in _v2_iter_disks(cfg):
        for tok in _v2_emit_qemu_our_disk(sec, kind, label, cfg[sec], efi_disk):
            print(tok)


def cmd_qemu_machine(path: str, audio: str) -> None:
    """For a bench: the guest PC as QEMU arguments, one a line — the runner adds -accel · -cpu and a `-drive if=none,id=<name>`
    for its own copy of each [disk.<name>] (that is where the cache settings are)."""
    r = resolve(path, "qemu")
    print("\n".join(ini_axes.qemu_drives(r, True, False) + ini_axes.qemu_machine(r, audio)))


def cmd_dosbox_machine(path: str, axis: str) -> None:
    """The machine lines of a DOSBox configuration: `<key> = <value>`."""
    for k, v in ini_axes.dosbox(resolve(path, axis), axis).items():
        print(f"{k} = {v}")


def cmd_runs_on(axis: str, path: str) -> None:
    """Exit 1 with the reason when `axis` (qemu · 86box · bochs · dosbox · dosbox-x · box) cannot run the ini; else what
    differs there from the ini — a runner puts these lines at the head of its result."""
    r = resolve(path, "" if axis == "box" else axis)
    for line in ini_axes.runs_on(r, axis):
        print(line)


def cmd_machine(path: str, key: str) -> None:
    """One value of the guest PC (ram_mb · cpu_model · machine …) with its default filled in; with --axis, as there."""
    v = resolve(path)["machine"].get(key)
    if v is None:
        sys.exit(1)
    print(v)


def _install_machine_cfgs(cfg: configparser.ConfigParser) -> list:
    """The configs of the machines `[install] machines =` puts in the install folder — a run
    of this ini must attach THEIR library disks too, or a machine started from the Manager
    finds its USB / media disk «(missing)» (2026-11-23)."""
    out = []
    if "install" in cfg:
        for m in cfg["install"].get("machines", "").split():
            mc = _load(m)
            _v2_validate(mc)
            out.append(mc)
    return out


def _picker_assets(cfg: configparser.ConfigParser) -> list:
    """The picker-only assets (`:discard` — config `disk = <name>`, kind = media, not media_writes = persist) of this ini
    and its [install] machines: a run attaches each as its source folder or as its baked image.  One whose folder is not on
    this computer is left out with a word about it — nothing to choose from it, and the rest of the machine runs; a slot
    that names a file of it does stop (_asset_file)."""
    out: list = []
    for c in [cfg] + _install_machine_cfgs(cfg):
        for sec, _kind, _label in _v2_iter_disks(c):
            name = c[sec].get(_LIB_DISK_MARK, "")
            if c[sec].get(_MEDIA_WRITES_MARK, "") == "discard" and name not in out and _asset_here(name):
                out.append(name)
    return out


def _asset_here(name: str) -> bool:
    if os.path.isdir(assets.folder(name)):
        return True
    print(f"config.py: ★asset «{name}» is not here ({assets.folder(name)}) — left out; "
          f"{assets.how_to_get(name)}", file=sys.stderr)
    return False


def cmd_folder_volumes(path: str) -> None:
    """§folder-vol: the ini's picker-only assets as OSA_FOLDER_VOLUMES entries («<guid>|<label>|<folder>»), one a line —
    what goes with `kvm-host-disks <ini> --folders`.  No baked image needed."""
    cfg = _load(path)
    _v2_validate(cfg)
    for name in _picker_assets(cfg):
        print(assets.folder_volume(name))


def cmd_kvm_host_disks(path: str, folders: bool = False) -> None:
    """Emit the pivot's KVM_HOST_DISKS list for the secondary host disks (the
    .efi disk is carried separately as OS_ADAPTER_DISK) — this ini's, then those
    of its [install] machines (each disk once).  `folders` = without the picker-only
    assets, which go as folder volumes (cmd_folder_volumes)."""
    cfg = _load(path)
    _v2_validate(cfg)
    toks: list = []
    seen: set = set()
    for c in [cfg] + _install_machine_cfgs(cfg):
        for t in _kvm_host_disk_toks(c):
            p = t.split(":", 1)[0]
            if p not in seen and not (folders and ":discard" in t):
                seen.add(p)
                toks.append(t)
    # ★`none`, never an empty line: the VMM reads an ABSENT KVM_HOST_DISKS as
    # «this is the machine itself — enumerate every block device»
    # (host_disk_enumerate_kernel).  An explicit value keeps a dev run off the
    # developer's real disks even if a wrapper (sudo) would drop an empty one.
    print(",".join(toks) if toks else "none")


# ---- Guest-view extraction for native baseline ---------------------- #



def _gpt_entries(img_path: str) -> list[tuple[int, int, str]]:
    """Every non-empty GPT partition as (first_lba, last_lba, name)."""
    with open(img_path, "rb") as f:
        f.seek(512)
        hdr = f.read(92)
        if hdr[:8] != b"EFI PART":
            raise SystemExit(
                f"{img_path} has no GPT signature — only OS Adapter "
                "GPT-wrapped images are derivable")
        part_entry_lba = struct.unpack("<Q", hdr[72:80])[0]
        num_entries    = struct.unpack("<I", hdr[80:84])[0]
        entry_size     = struct.unpack("<I", hdr[84:88])[0]
        f.seek(part_entry_lba * 512)
        entries_blob = f.read(num_entries * entry_size)

    out: list[tuple[int, int, str, str]] = []
    for i in range(num_entries):
        e = entries_blob[i*entry_size : (i+1)*entry_size]
        if bytes(e[:16]) == b"\x00" * 16:
            continue
        first = struct.unpack("<Q", e[32:40])[0]
        last  = struct.unpack("<Q", e[40:48])[0]
        # GPT entry name: 36 UTF-16LE code units at offset 56, NUL-terminated.
        name  = e[56:128].decode("utf-16-le", "replace").split("\x00", 1)[0]
        g = e[16:32]                     # Partition unique GUID (mixed-endian)
        guid = (f"{g[3]:02X}{g[2]:02X}{g[1]:02X}{g[0]:02X}-"
                f"{g[5]:02X}{g[4]:02X}-{g[7]:02X}{g[6]:02X}-"
                f"{g[8]:02X}{g[9]:02X}-" + "".join(f"{b:02X}" for b in g[10:16]))
        out.append((first, last, name, guid))
    return out


def _gpt_partition_guid_canonical(img_path: str, part_index: int = 1) -> str:
    """Read the on-disk Partition Unique GUID of the Nth non-empty GPT
    partition in `img_path` and return it as canonical text
    `XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX`.

    The GPT GUID byte layout in the partition entry is mixed-endian: the
    first three fields are little-endian on disk (so the canonical text
    reverses bytes 0-3, 4-5, 6-7), the last two are big-endian (text takes
    bytes 8-9 and 10-15 as-is).  Mirrors src/fs/volume_ref.c parse_guid.

    Used by `_v2_resolve_media_to_volume_ref` to translate `_media =
    <section>:<path>` into a `gpt:<guid>:<path>` volume-ref at topology-
    emit time.  `part_index` is 1-based; default 1 = first non-empty
    partition (matches single-FS image layouts from build-test-fs.sh).
    """
    with open(img_path, "rb") as f:
        f.seek(512)
        hdr = f.read(92)
        if hdr[:8] != b"EFI PART":
            raise SystemExit(
                f"_media: '{img_path}' has no GPT signature — referenced "
                "disk must be GPT-formatted (build-test-fs.sh --gpt)")
        part_entry_lba = struct.unpack("<Q", hdr[72:80])[0]
        num_entries    = struct.unpack("<I", hdr[80:84])[0]
        entry_size     = struct.unpack("<I", hdr[84:88])[0]
        f.seek(part_entry_lba * 512)
        entries_blob = f.read(num_entries * entry_size)

    seen = 0
    for i in range(num_entries):
        e = entries_blob[i*entry_size : (i+1)*entry_size]
        type_guid = bytes(e[:16])
        if type_guid == b"\x00" * 16:
            continue
        seen += 1
        if seen != part_index:
            continue
        g = e[16:32]
        return (f"{g[3]:02X}{g[2]:02X}{g[1]:02X}{g[0]:02X}-"
                f"{g[5]:02X}{g[4]:02X}-"
                f"{g[7]:02X}{g[6]:02X}-"
                f"{g[8]:02X}{g[9]:02X}-"
                f"{g[10]:02X}{g[11]:02X}{g[12]:02X}"
                f"{g[13]:02X}{g[14]:02X}{g[15]:02X}").lower()

    raise SystemExit(
        f"_media: '{img_path}' has fewer than {part_index} non-empty "
        "GPT partitions")


def _v2_media_ref(cfg: configparser.ConfigParser, target_inst: str, slot: str, raw_value: str) -> tuple[str, str, str]:
    """`<slot>_media = <section>:/<path>` → (asset name, "", path) for a file of a library asset (kind = media: found in
    its source folder, no baked image needed), or ("", image file, path) for one inside any other backing=file disk."""
    where = f"v2 [{target_inst}] `{slot}_media = {raw_value}`"
    sec, colon, path = raw_value.partition(":")
    sec, path = sec.strip(), path.strip()
    if not colon:
        raise SystemExit(f"{where}: expected `<section>:<path>`")
    if not path.startswith("/"):
        raise SystemExit(f"{where}: path must be absolute (start with '/')")
    if sec not in cfg:
        raise SystemExit(f"{where}: referenced section [{sec}] not found")
    if _v2_classify_section(sec)[0] != "disk":
        raise SystemExit(f"{where}: [{sec}] is not a host-disk section (expected `[KIND.label]`)")
    mode, src, _ = _v2_disk_backing(cfg[sec])
    if mode != "file":
        raise SystemExit(f"{where}: [{sec}] uses backing={mode!r}; _media requires backing=file")
    if cfg[sec].get(_LIB_KIND_MARK, "") == "media":
        name = cfg[sec][_LIB_DISK_MARK]
        if not os.path.isfile(assets.folder(name) + path):
            raise SystemExit(f"{where}: ★no {path} in asset «{name}» ({assets.folder(name)}) — "
                             f"{assets.how_to_get(name, path)}")
        return name, "", path
    if not os.path.isfile(src):
        raise SystemExit(f"{where}: image '{src}' missing — build it first" + (f" (make {src})" if src.startswith(LIB_DIR) else ""))
    return "", src, path


def _v2_resolve_media_to_volume_ref(cfg: configparser.ConfigParser, target_inst: str, slot: str, raw_value: str) -> str:
    """`<slot>_media` → the `gpt:<guid>:<path>` volume-ref TOPOLOGY.INI carries.  `meta:/<path>` passes through: it names
    the machine folder itself (fs/volume.h ref grammar), where the file must be seeded (`meta_seed`)."""
    if raw_value.startswith("meta:"):
        return raw_value
    name, img, path = _v2_media_ref(cfg, target_inst, slot, raw_value)
    return f"gpt:{assets.guid(name) if name else _gpt_partition_guid_canonical(img)}:{path}"


def _v2_resolve_media_to_host_file(cfg: configparser.ConfigParser, target_inst: str, slot: str,
                                   raw_value: str) -> tuple[str, str]:
    """`<slot>_media` → (where, path) for an axis that opens real host files (86Box): where = the asset's folder — the file
    is <where><path> — or an image 86run.sh must take the file out of."""
    if raw_value.startswith("meta:"):
        raise SystemExit(
            f"v2 [{target_inst}] `{slot}_media = {raw_value}`: meta: media "
            "cannot be attached to a host-file oracle (86Box) — no host image")
    name, img, path = _v2_media_ref(cfg, target_inst, slot, raw_value)
    return (assets.folder(name) if name else os.path.abspath(img)), path


def cmd_bochs_devices(path: str) -> None:
    print("\n".join(ini_axes.bochs_drives(resolve(path, "bochs"))))


def cmd_topology_ini(path: str) -> None:
    """Emit /TOPOLOGY.INI body for the target instance.  See
    cmd_topology_ini_v2 for the per-slot mapping rules."""
    cfg = _load(path)
    _v2_validate(cfg)
    cmd_topology_ini_v2(cfg)


def cmd_guest_images(path: str) -> None:
    """One line per `[IMG.*]` guest disk: name, source, size, style (tab-separated)."""
    cfg = _load(path)
    _v2_validate(cfg)
    for sec, kind, _label in _v2_iter_disks(cfg):
        if kind != _IMG_HEAD:
            continue
        f = cfg[sec]
        print("\t".join([_img_file_name(sec),
                         f.get("image", "").strip() or "-",
                         f.get("size_mb", "").strip() or "-",
                         f.get("blank_style", "").strip().lower() or "partitioned"]))


def _c_section(cfg) -> str:
    """The guest C: image section — the target instance's `primary_master_target`, or its first VirtIO disk when nothing is there."""
    _efi, target = _v2_find_efi_disk(cfg)
    sec = next((v for s in ("primary_master", *(f"virtio_blk{n}" for n in range(1, 5)))
                if (v := cfg[target].get(s + _V2_TARGET_SUFFIX, "").strip())), "")
    if sec.split(".", 1)[0].upper() != _IMG_HEAD:
        raise SystemExit(f"config.py: primary_master_target is '{sec or 'unset'}', not an [IMG.*] C: image")
    return sec


def cmd_c_image_name(path: str) -> None:
    """The C: run copy's file name in $OSA_POOL (e.g. C.IMG)."""
    cfg = _load(path)
    _v2_validate(cfg)
    print(_img_file_name(_c_section(cfg)))


def cmd_c_image_source(path: str) -> None:
    """The C: image's source (`image =` — a master / fixture); rc 1 for a blank C:."""
    cfg = _load(path)
    _v2_validate(cfg)
    src = cfg[_c_section(cfg)].get("image", "").strip()
    if not src:
        sys.exit(1)
    print(src)


def cmd_img_prep(path: str) -> None:
    """Make the flat raw images _img_baseline_path names (oracle axes)."""
    cfg = _load(path)
    _v2_validate(cfg)
    for sec, kind, _label in _v2_iter_disks(cfg):
        if kind != _IMG_HEAD:
            continue
        out = _img_baseline_path(cfg, sec)
        if os.path.exists(out):
            continue
        f = cfg[sec]
        src = f.get("image", "").strip()
        if src:
            subprocess.run(["tools/osad.py", "path", src], check=True,
                           stdout=subprocess.DEVNULL)
        else:
            args = ["tools/make-guest-image.sh", "--size-mb", f.get("size_mb").strip()]
            if f.get("blank_style", "").strip().lower() == "raw":
                args.append("--raw")
            os.makedirs(os.path.dirname(out), exist_ok=True)
            subprocess.run(args + [out], check=True)
        print(out)


def cmd_build_deps(path: str, folders: bool = False) -> None:
    """The library images a run needs baked first, one a line (`folders` = the picker-only
    assets go as folder volumes, so not theirs)."""
    cfg = _load(path)
    _v2_validate(cfg)
    seen: set[str] = set()
    for sec, _kind, _label in _v2_iter_disks(cfg):
        f = cfg[sec]
        name, img = f.get(_LIB_DISK_MARK, ""), f.get("image", "").strip()
        if not name or img in seen:
            continue
        if f.get(_LIB_KIND_MARK, "") == "media" and (
                not os.path.isdir(assets.folder(name))
                or (folders and f.get(_MEDIA_WRITES_MARK, "") == "discard")):
            continue
        seen.add(img)
        print(img)


# ================================================================== #
# the inside form (what ini_v3.py lowers an ini to)                            #
# ================================================================== #

# Devices (video · addon3d · sound1..4 · midi_out · nic1 · com/lpt) are NOT in
# this set: their keys come from tools/devspec.py — `<slot> = <device>` and
# `<slot>_<option> = <value>` — and are checked by _dev_check below.
#
# SETUP.INI 노출 키 (design doc 부록 A).  인스턴스 sub-section 에서 받아
# 메타 파티션의 /SETUP.INI 본문으로 흘림.  여기 없는 키가 인스턴스
# section 에 있으면 BOOT 키 (priority/timeout) 가 아닌 한 unknown-key
# error 로 보고.
_V2_SETUP_KEYS = frozenset({
    "ram_mb", "machine", "system_bios", "cpu_model", "cpu_mhz",
    "serial_enabled", "parallel_enabled", "usb_printer", "usb_controller", "usb_port1", "usb_port2",
    "usb_port3", "usb_port4", "usb2_card", "virtio_rng", "virtio", "onboard_ide", "virtio_blk", "virtio_scsi",
    "ivshmem", "ivshmem_mode", "ivshmem_size", "ivshmem_vectors", "ivshmem_name", "ivshmem_server", "vhost_user1", "vhost_user1_socket", "vhost_user1_tag", "vhost_user2", "vhost_user2_socket", "vhost_user2_tag", "usb_port5", "usb_port6", "usb_port7", "usb_port8",
    "usb_port1_device", "usb_port2_device", "usb_port3_device", "usb_port4_device",
    "usb_port5_device", "usb_port6_device", "usb_port7_device", "usb_port8_device", "mouse_rate",
    "pcspk_enabled", "pcspk_backend", "onboard_audio", "onboard_mic_in", "onboard_line_in",
    "overscan", "monitor_edid", "monitor_refresh", "monitor2_host",
    "usb_auto_mount", "usb_auto_floppy", "usb_auto_cd",
    "snapshot_dir", "capture_dir",
    "dbgport_e9_enabled", "dbgport_402_enabled",
    "debug_output",
    "unittester",
    "macro_enabled",
    "post_dwell_sec", "post_with_period_bios",
    "hv_apic",
})

# The flat device keys before the slot model (2026-11-16) — refused with a pointer
# to tools/migrate-device-keys.py rather than a bare "unknown key".
_LEGACY_DEVICE_KEYS = frozenset({
    "video_card", "voodoo", "voodoo_fb", "voodoo_tex", "voodoo_threads", "voodoo_sli",
    "sb16_enabled", "adlib_enabled", "mpu401_enabled", "mpu401_base", "sb_model", "sb_base",
    "sb_irq", "sb_dma", "sb_dma16", "sb_dsp", "sb_opl", "emu_base", "emu_ram",
    "gus_enabled", "gus_model", "gus_base", "gus_irq", "gus_dma", "gus_ram",
    "midi_synth", "midi_model", "nic_enabled", "nic_backend", "ipx_tunnel", "nic_mac",
})

# BOOT.INI 키 — 인스턴스 section 안에 같이 살되 /BOOT.INI 로 분리해 흘림.
_V2_BOOT_KEYS = frozenset({"priority", "timeout"})

# 컴파일타임 키 — 인스턴스 section 에 살되 메타 파티션엔 안 가고 .efi 빌드의
# generated_config.h 매크로로만 흐름.  smp 는 게스트 MP 테이블에, cpu 는
# QEMU `-cpu` / Bochs cpu model 선택에 쓰임.
_V2_COMPILE_KEYS = frozenset({"smp", "cpu"})

# 이미지 빌드 시점에 메타파티션으로 직접 흘러가는 키.  initial_state 는
# 스냅샷 파일 경로 (ini 파일 기준 상대) — make-machine-dir.sh 가 mcopy 해서
# /SNAPSHOT/SNAPINIT.BIN 으로 baked-in.  부팅 시 L1 이 SNAPINIT.BIN 을
# slot 0 보다 먼저 시도해 experiment-defined 시작점에서 출발.  DEBUG_MODE
# 와 무관 항상 동작.
_V2_BUILD_KEYS = frozenset({"initial_state", "meta_seed"})

# 오라클 축 전용 키 — 인스턴스 section 에 살되 **우리 제품 설정에는 안 간다**
# (SETUP.INI 로도, generated_config.h 로도 흐르지 않는다).  오라클 런처가
# `config.py get` 으로 직접 읽는다.
#
# `nic_net` (none|slirp, 기본 none): 86Box 축의 NIC 백엔드.  기본이 none 인
# 이유는 tools/86run.sh 의 같은 자리에 적혀 있다 — 레지스터 표면을 대조하는
# L0/L1 시나리오에 살아있는 NAT 을 한쪽에만 주면 diff 가 오염된다.  지속
# 트래픽 라운드(ne2klive)만 켠다.
_V2_ORACLE_KEYS = frozenset({"nic_net"})

# 토폴로지 슬롯 — 인스턴스 section 의 평탄 키.  값이 곧 그 슬롯에 들어갈
# 게스트 장치 종류.  게스트 C: 는 보통 `primary_master = hdd` +
# `primary_master_target = IMG.c` (docs/platform/DESIGN-GUEST-DISK.md).
_V2_IDE_SLOT_KEYS = frozenset({
    "primary_master", "primary_slave", "secondary_master", "secondary_slave",
})
_V2_FDD_SLOT_KEYS = frozenset({"floppy_a", "floppy_b"})
_V2_SLOT_KEYS     = _V2_IDE_SLOT_KEYS | _V2_FDD_SLOT_KEYS
# §usb-msc (DESIGN-P4-CLASS U5) — the guest USB controller's root ports.  The
# slot key itself is a SETUP key ([ports] usb_portN = none|keyboard|mouse|storage|device — device without usb_portN_device = (auto));
# `usb_portN = storage` + `usb_portN_target = <disk>` puts that disk there as a
# USB mass-storage device (TOPOLOGY.INI `[hdd.N] ide = usb_portN`).
_V2_USB_SLOT_KEYS = ("usb_port1", "usb_port2", "usb_port3", "usb_port4",   # 3-4 = ICH2 USB #2 (P3b)
                     "usb_port5", "usb_port6", "usb_port7", "usb_port8")   # §7A E1 — the USB 2.0 card

# §virtio-blk (DESIGN-PARAVIRT-DEVICES V1) — a virtio-blk PCI device per slot.  `virtio_blkN = hdd` +
# `virtio_blkN_target = <disk>` (the IDE HDD shape) → TOPOLOGY.INI `[hdd.N] ide = virtio_blkN`.  PCI classes only.
_V2_VIRTIO_SLOT_KEYS = ("virtio_blk1", "virtio_blk2", "virtio_blk3", "virtio_blk4")
# §virtio-scsi (V1e) — the targets of the one virtio-scsi controller.  `virtio_scsiN = hdd` + `_target = <disk>` or
# `virtio_scsiN = cd | dvd | writer` (+ `_media = <section>:/<path>`) → TOPOLOGY.INI `[hdd.N|cd.N] ide = virtio_scsiN`.
_V2_VSCSI_SLOT_KEYS = ("virtio_scsi1", "virtio_scsi2", "virtio_scsi3", "virtio_scsi4")

_V2_IDE_SLOT_VALUES = frozenset({"hdd", "cd"})            # 비어있어도 OK = 슬롯 없음
_V2_FDD_SLOT_VALUES = frozenset({"5.25", "3.5_hd", "3.5_ed"})

# FDD form-factor → CMOS 캐노니컬 (/TOPOLOGY.INI 본문).  Setup UI 의 group
# 표기 (src/ui/ui_setup.c:1832-1847) 와 1:1.
_V2_FDD_CANONICAL = {
    "5.25":   "1.2M",
    "3.5_hd": "1.44M",
    "3.5_ed": "2.88M",
}

# FDD form-factor → Bochs `floppyX: type=<tok>` drive token (no media).  Bochs
# declares an empty drive with the media-capacity token: type=1_2 = 5.25" 1.2M
# drive, type=1_44 = 3.5" 1.44M, type=2_88 = 3.5" 2.88M (bochsrc sample line 27).

# IDE 슬롯 → /TOPOLOGY.INI 의 `ide=` 값 (= QEMU `bus=ide.X,unit=Y` 의 인간
# 읽기 라벨).  v1 의 `_IDE_POSITIONS` 와 정확히 1:1.
_V2_IDE_SLOT_LABELS = ("primary_master", "primary_slave", "secondary_master", "secondary_slave")

# 슬롯별 옵션 키 — `<slot>_target` (HDD whole-disk passthrough) / `<slot>_media`
# (CD/FDD 파일 단위 — Phase 1 reject).
_V2_TARGET_SUFFIX = "_target"
_V2_MEDIA_SUFFIX  = "_media"


def _v2_slot_keys_all() -> set:
    """SETUP/BOOT/COMPILE 키 외에 인스턴스 section 이 받는 슬롯 관련 키들."""
    keys = set(_V2_SLOT_KEYS)
    for s in _V2_SLOT_KEYS:
        keys.add(s + _V2_TARGET_SUFFIX)
        keys.add(s + _V2_MEDIA_SUFFIX)
    for s in _V2_USB_SLOT_KEYS:                 # §usb-msc — the slot key is a SETUP key
        keys.add(s + _V2_TARGET_SUFFIX)
    for s in _V2_VIRTIO_SLOT_KEYS:              # §virtio-blk
        keys.add(s)
        keys.add(s + _V2_TARGET_SUFFIX)
    for s in _V2_VSCSI_SLOT_KEYS:               # §virtio-scsi
        keys.add(s)
        keys.add(s + _V2_TARGET_SUFFIX)
        keys.add(s + _V2_MEDIA_SUFFIX)
    return keys


def _v2_split_path(section: str) -> list[str]:
    """Dotted section → components.  `IDE.boot.main` → ['IDE','boot','main']."""
    return section.split(".")


def _v2_classify_section(section: str) -> tuple[str, dict]:
    """Classify a v2 section into one of:
       ('experiment', {}), ('host', {}), ('disk', {'kind','label'}),
       ('instance', {'disk','inst'}),
       ('part',     {'disk','part'}),                — Phase 1 reject path
       ('unknown',  {})                              — error
    Pure structural parsing; semantic validation comes later.
    Note: v2 has NO attach sub-section.  Host-disk → guest-slot bindings
    live inside the instance section as flat keys (see _V2_SLOT_KEYS).
    """
    parts = _v2_split_path(section)
    if section in ("experiment", "host", "install"):
        return section, {}
    head = parts[0].upper()
    if head not in _DEVICE_HEADS:
        return "unknown", {}
    if len(parts) == 1:
        # Bare [USB] — v1 shorthand.  In v2 we require an explicit label.
        return "unknown", {}
    if len(parts) == 2:
        return "disk", {"kind": head, "label": parts[1]}
    # 3+ parts: instance / part under a disk.
    disk_section = f"{parts[0]}.{parts[1]}"
    if len(parts) == 3:
        if parts[2] == "part":
            return "unknown", {}      # `[X.Y.part]` ill-formed
        return "instance", {"disk": disk_section, "inst": parts[2]}
    if len(parts) == 4 and parts[2] == "part":
        return "part", {"disk": disk_section, "part": parts[3]}
    return "unknown", {}


def _v2_iter_disks(cfg: configparser.ConfigParser):
    """Yield (section_name, kind, label) for every top-level disk section."""
    for s in cfg.sections():
        cls, info = _v2_classify_section(s)
        if cls == "disk":
            yield s, info["kind"], info["label"]


def _v2_iter_instances_of(cfg: configparser.ConfigParser, disk: str):
    """Yield (section_name, inst_label) for instance sub-sections of `disk`."""
    for s in cfg.sections():
        cls, info = _v2_classify_section(s)
        if cls == "instance" and info["disk"] == disk:
            yield s, info["inst"]


def _v2_iter_slots(cfg: configparser.ConfigParser, inst: str):
    """Yield (slot_key, slot_value) for non-empty topology slot keys in
    the given instance section.  Order = fixed canonical (IDE first in
    primary_slave/secondary_master/secondary_slave, then FDD a/b)."""
    section = cfg[inst]
    for k in _V2_IDE_SLOT_LABELS:
        v = section.get(k, "").strip().lower()
        if v:
            yield k, v
    for k in ("floppy_a", "floppy_b"):
        v = section.get(k, "").strip().lower()
        if v:
            yield k, v


def _v2_find_efi_disk(cfg: configparser.ConfigParser) -> tuple[str, str]:
    """Locate the singleton .efi-bearing disk + its target instance ref.
    Errors out if missing, duplicated, or pointing to a non-existent
    instance.  Phase 1: target must live on the same disk."""
    hits: list[tuple[str, str]] = []
    for sec, _kind, _label in _v2_iter_disks(cfg):
        target = cfg[sec].get("os_adapter", "").strip()
        if target:
            hits.append((sec, target))
    if not hits:
        raise SystemExit(
            "v2 config error: no disk carries the `os_adapter = <inst_ref>` key. "
            "Exactly one disk must mark itself as the .efi host."
        )
    if len(hits) > 1:
        names = ", ".join(s for s, _ in hits)
        raise SystemExit(
            f"v2 config error: `os_adapter =` is set on multiple disks ({names}). "
            "Phase 1 allows exactly one .efi-bearing disk."
        )
    disk, target = hits[0]
    if target not in cfg:
        raise SystemExit(
            f"v2 config error: `os_adapter = {target}` points to a missing "
            f"section.  Declare [{target}] as the instance sub-section."
        )
    cls, info = _v2_classify_section(target)
    if cls != "instance":
        raise SystemExit(
            f"v2 config error: `os_adapter = {target}` does not name an "
            f"instance sub-section (classified as '{cls}')."
        )
    # Phase 1: target instance must live on the same disk that bears .efi.
    if info["disk"] != disk:
        raise SystemExit(
            f"v2 config error: `.efi` disk ({disk}) and target instance disk "
            f"({info['disk']}) differ.  Phase 1 requires same disk; cross-disk "
            "ref support is on the post-Phase-1 roadmap."
        )
    return disk, target


def _install_validate(cfg: configparser.ConfigParser) -> None:
    """[install] — how the harness lays out the INSTALL FOLDER this ini runs in
    (docs/platform/DESIGN-INSTALL-LAYOUT.md · OS Adapter Manager):

      boot     = machine | manager   what comes up: this ini's machine (default — every
                                     ini before 2026-11-18) or OS Adapter Manager, the
                                     GRUB entry a fresh install has
      self     = yes | no            this ini's own machine is in machines/ (default yes).
                                     `no` + boot = manager = the first-install state
      machines = <ini> …             more machines to put in machines/, each named after
                                     its ini (paths from the repo root, space-separated)
    """
    if "install" not in cfg:
        return
    sec = cfg["install"]
    for k in sec:
        if k not in ("boot", "self", "machines"):
            raise SystemExit(f"v2 config error: [install] {k} — unknown key (boot · self · machines).")
    boot = sec.get("boot", "machine").strip().lower()
    self_ = sec.get("self", "yes").strip().lower()
    if boot not in ("machine", "manager"):
        raise SystemExit(f"v2 config error: [install] boot = {boot} — machine | manager.")
    if self_ not in ("yes", "no"):
        raise SystemExit(f"v2 config error: [install] self = {self_} — yes | no.")
    if boot == "machine" and self_ == "no":
        raise SystemExit("v2 config error: [install] boot = machine needs self = yes "
                         "(the machine that boots is this ini's own).")
    for m in sec.get("machines", "").split():
        if not os.path.isfile(m):
            raise SystemExit(f"v2 config error: [install] machines: no such ini {m} "
                             "(paths are from the repo root).")


def _v2_validate(cfg: configparser.ConfigParser) -> None:
    """Whole-file structural validation.  Rejects v1 leftovers, Phase 1
    unsupported shapes, and unknown sections with clear messages.
    (That the file is v3 is _load's check.)"""
    if "host" not in cfg:
        raise SystemExit("v2 config error: missing [host] section.")

    # v1 leftover sections that must not appear in a v2 file.
    for legacy in ("guest", "boot", "cmos"):
        if legacy in cfg:
            raise SystemExit(
                f"v2 config error: [{legacy}] is a v1-only section.  In v2 "
                "its keys move into the instance sub-section (BOOT/SETUP) or "
                "into [experiment] (rtc_seed)."
            )

    # Structural classification of every section + per-disk instance count.
    per_disk_inst: dict[str, list[str]] = {}
    for s in cfg.sections():
        cls, info = _v2_classify_section(s)
        if cls in ("experiment", "host", "install"):
            continue
        if cls == "unknown":
            raise SystemExit(
                f"v2 config error: section [{s}] does not match any known "
                "v2 shape (disk / instance).  Check spelling and dot count.  "
                "v2 forbids the v1 bare-head shorthand (e.g. [USB] without "
                "a label).  Note: attach sub-sections were removed in the "
                "current schema — host→slot bindings live as flat keys in "
                "the instance section."
            )
        if cls == "part":
            raise SystemExit(
                f"v2 config error: [{s}] is a generic-partition sub-section.  "
                "Phase 1 does not support `.part.*` — only OS Adapter instance "
                "sub-sections.  Post-Phase-1 roadmap item."
            )
        if cls == "instance":
            per_disk_inst.setdefault(info["disk"], []).append(s)

    for disk, insts in per_disk_inst.items():
        if len(insts) > 1:
            names = ", ".join(insts)
            raise SystemExit(
                f"v2 config error: disk [{disk}] holds multiple instance "
                f"sub-sections ({names}).  Phase 1 allows at most one "
                "instance per disk; multi-instance is post-Phase-1."
            )

    _install_validate(cfg)

    # Resolve .efi singleton (also validates target).
    efi_disk, target = _v2_find_efi_disk(cfg)

    # ★The .efi disk is OUR boot disk (ESP + META) — never the guest's.  The guest's
    # C: used to live inside it (a GPT region behind a «virtual MBR»); that model is
    # gone (docs/platform/DESIGN-GUEST-DISK.md), so a disk spec on it is an old ini.
    ef = cfg[efi_disk]
    if ef.get("build", "").strip().lower() != "synthesize" or any(
            k in ef for k in ("image", "backing", "size_mb", "blank_style")):
        raise SystemExit(
            f"v2 config error: [{efi_disk}] is our boot disk — it takes only "
            "`build = synthesize` + `os_adapter = …`.  The guest's C: is an image "
            "file now: `[IMG.c] image = <master>` (or `size_mb` + `blank_style`) and "
            "`primary_master = hdd` + `primary_master_target = IMG.c` in the instance "
            "(docs/platform/DESIGN-GUEST-DISK.md).")
    for sec, kind, _label in _v2_iter_disks(cfg):
        if kind != _IMG_HEAD:
            continue
        f = cfg[sec]
        bad = [k for k in f if k not in _IMG_KEYS]
        if bad:
            raise SystemExit(f"v2 config error: [{sec}] unknown key(s) {bad} — an IMG "
                             f"disk takes {sorted(_IMG_KEYS)}.")
        has_img, has_size = bool(f.get("image", "").strip()), bool(f.get("size_mb", "").strip())
        if has_img == has_size:
            raise SystemExit(f"v2 config error: [{sec}] needs exactly one of `image =` "
                             "(a master) or `size_mb =` (a blank disk).")
        # (no existence check: a fixture `image = build/fixtures/…` is a make product
        #  that does not exist yet when make parses the ini)
        if f.get("blank_style", "").strip().lower() not in ("", "raw", "partitioned"):
            raise SystemExit(f"v2 config error: [{sec}] blank_style must be raw | partitioned.")
        if has_img and "blank_style" in f:
            raise SystemExit(f"v2 config error: [{sec}] blank_style is for a blank disk "
                             "(size_mb), not a master.")

    # Instance keys must be SETUP / BOOT / COMPILE / topology slot / _target /
    # _media keys.  _media is Phase-1-rejected separately below.
    allowed_scalars = (_V2_SETUP_KEYS | _V2_BOOT_KEYS | _V2_COMPILE_KEYS
                       | _V2_BUILD_KEYS | _V2_ORACLE_KEYS | _v2_slot_keys_all())
    for s, _inst in _v2_iter_instances_of(cfg, efi_disk):
        legacy = sorted(k for k in cfg[s] if k in _LEGACY_DEVICE_KEYS)
        if legacy:
            raise SystemExit(
                f"v2 config error: [{s}] uses the flat device keys {legacy}, which became "
                "slot keys on 2026-11-16 (video · addon3d · sound1-4 · midi_out · nic1 — "
                "tools/devspec.py).  Convert the file with tools/migrate-device-keys.py.")
        dev_keys, _ = _dev_resolve(s, cfg[s])
        _machine_check(s, cfg[s])
        for opt in cfg[s]:
            if opt not in allowed_scalars and opt not in dev_keys:
                raise SystemExit(
                    f"v2 config error: unknown key `{opt}` in instance "
                    f"[{s}].  Allowed: SETUP {sorted(_V2_SETUP_KEYS)}, "
                    f"BOOT {sorted(_V2_BOOT_KEYS)}, COMPILE "
                    f"{sorted(_V2_COMPILE_KEYS)}, BUILD "
                    f"{sorted(_V2_BUILD_KEYS)}, ORACLE "
                    f"{sorted(_V2_ORACLE_KEYS)}, topology slots "
                    f"{sorted(_V2_SLOT_KEYS)}, plus `<slot>_target` "
                    "(HDD whole-disk passthrough), and the device slots of "
                    "tools/devspec.py (video · addon3d · sound1-4 · midi_out · nic1 · "
                    "com1-2 · lpt1 and `<slot>_<option>`)."
                )

    # `machine` 과 그 옛 철자 `system_bios` 를 같이 쓰면 어느 쪽이 이기는지는
    # /SETUP.INI 안의 줄 순서가 정하게 된다 — 같은 사실을 두 번 적는 것이라
    # 조용히 갈릴 수 있다.  하나만 쓰게 강제한다.
    for s_inst, _inst in _v2_iter_instances_of(cfg, efi_disk):
        if "machine" in cfg[s_inst] and "system_bios" in cfg[s_inst]:
            raise SystemExit(
                f"v2 config error: [{s_inst}] 이 `machine` 과 `system_bios` 를 "
                "함께 지정했다.  같은 사실의 새/옛 철자라 하나만 써라 "
                "(`system_bios = real` == `machine = p65up5`)."
            )

    # §virtio-opt — every VirtIO device hangs on Machine ▶ Board & BIOS ▶ VirtIO (`virtio = on`), as in Setup.
    _vio_on = cfg[target].get("virtio", "").strip().lower() in ("on", "yes", "true", "1")
    _vio_used = [k for k in _V2_VIRTIO_SLOT_KEYS + _V2_VSCSI_SLOT_KEYS if cfg[target].get(k, "").strip()]
    if cfg[target].get("virtio_rng", "").strip().lower() in ("on", "yes", "true", "1"):
        _vio_used.append("virtio_rng")
    _vio_used += [k for k, v in cfg[target].items() if k.startswith("nic") and v.strip().lower() == "virtio_net"]
    if _vio_used and not _vio_on:
        raise SystemExit(
            f"v2 config error: {', '.join('`' + k + '`' for k in _vio_used)} need `virtio = on` "
            f"(Machine ▶ Board & BIOS ▶ VirtIO) — §virtio-opt.")

    # Slot-value sanity + _target / _media handling.
    target_uses: dict[str, str] = {}     # host_disk → slot_key
    for slot in (list(_V2_IDE_SLOT_KEYS) + list(_V2_USB_SLOT_KEYS) + list(_V2_VIRTIO_SLOT_KEYS)
                 + list(_V2_VSCSI_SLOT_KEYS)):
        v = cfg[target].get(slot, "").strip().lower()
        is_usb = slot in _V2_USB_SLOT_KEYS
        if slot in _V2_VSCSI_SLOT_KEYS:
            tv = cfg[target].get(slot + _V2_TARGET_SUFFIX, "").strip()
            if v not in ("", "hdd", "cd") or (v == "hdd") != bool(tv):
                raise SystemExit(
                    f"v2 config error: `{slot}` = hdd (with `{slot}_target`) or cd | dvd | writer (with an optional `{slot}_media`) "
                    f"(got `{slot} = {v or '(empty)'}`, target {tv or '(none)'}) — §virtio-scsi.")
        elif slot in _V2_VIRTIO_SLOT_KEYS:
            tv = cfg[target].get(slot + _V2_TARGET_SUFFIX, "").strip()
            if (v == "hdd") != bool(tv) or (v and v != "hdd"):
                raise SystemExit(
                    f"v2 config error: `{slot} = hdd` and `{slot}_target = <disk>` go together "
                    f"(got `{slot} = {v or '(empty)'}`, target {tv or '(none)'}) — §virtio-blk.")
        elif is_usb:
            tv = cfg[target].get(slot + _V2_TARGET_SUFFIX, "").strip()
            if (v == "storage") != bool(tv):
                raise SystemExit(
                    f"v2 config error: `{slot} = storage` and `{slot}_target = <disk>` go "
                    f"together (got `{slot} = {v or '(empty)'}`, target {tv or '(none)'}) — "
                    "§usb-msc, DESIGN-P4-CLASS U5.")
        elif v and v not in _V2_IDE_SLOT_VALUES:
            raise SystemExit(
                f"v2 config error: slot `{slot}` value must be one of "
                f"hdd, cd, dvd, writer or empty; got '{v}'."
            )
        tk = slot + _V2_TARGET_SUFFIX
        tv = cfg[target].get(tk, "").strip()
        if tv:
            if v != ("storage" if is_usb else "hdd"):
                raise SystemExit(
                    f"v2 config error: `{tk}` set but slot `{slot}` is "
                    f"'{v or '(empty)'}', not 'hdd'.  _target is for HDD "
                    "slots only."
                )
            if tv not in cfg:
                raise SystemExit(
                    f"v2 config error: `{tk} = {tv}` references missing "
                    "host disk section."
                )
            cls, _info = _v2_classify_section(tv)
            if cls != "disk":
                raise SystemExit(
                    f"v2 config error: `{tk} = {tv}` does not name a "
                    f"top-level disk section (classified '{cls}')."
                )
            if cfg[tv].get(_LIB_KIND_MARK, "") == "media":
                raise SystemExit(
                    f"v2 config error: `{tk} = {tv}` — [{tv}] 는 kind = media 라이브러리 디스크라 "
                    "picker 전용이다 (실행마다 사본을 안 만들고 원본을 읽기 전용으로 붙인다).  게스트 "
                    "슬롯에 붙일 디스크는 tools/disks/<이름>/disk.ini 에 kind = guest.")
            if tv == efi_disk:
                raise SystemExit(
                    f"v2 config error: `{tk} = {tv}` points at the .efi "
                    "disk — our own boot disk is never a guest disk "
                    "(docs/platform/DESIGN-GUEST-DISK.md)."
                )
            if tv in target_uses:
                raise SystemExit(
                    f"v2 config error: host disk [{tv}] is target of both "
                    f"`{target_uses[tv]}_target` and `{tk}`.  Each host "
                    "disk binds to at most one slot."
                )
            target_uses[tv] = slot
        mk = slot + _V2_MEDIA_SUFFIX
        mv = "" if is_usb else cfg[target].get(mk, "").strip()
        if mv:
            if v != "cd":
                raise SystemExit(
                    f"v2 config error: `{mk} = {mv}` requires `{slot} = cd`"
                    f" (got `{slot} = {v!r}`).  Use _target for whole-disk "
                    "HDD passthrough."
                )
            # Shape check only; GUID resolve happens at topology-emit time
            # so that build order (disk image built before topology-ini)
            # stays a Make-level dep, not a validation-time IO.
            if ":" not in mv or not mv.split(":", 1)[1].startswith("/"):
                raise SystemExit(
                    f"v2 config error: `{mk} = {mv}` malformed — expected "
                    "`<host-disk-section>:/<absolute-path>`"
                )
    for sec, kind, _label in _v2_iter_disks(cfg):
        if kind == _IMG_HEAD and sec not in target_uses:
            raise SystemExit(
                f"v2 config error: [{sec}] is not attached — name it in a "
                f"`<slot>_target = {sec}` (an image disk has no auto-mount).")
    for slot in _V2_FDD_SLOT_KEYS:
        v = cfg[target].get(slot, "").strip().lower()
        if v and v not in _V2_FDD_SLOT_VALUES:
            raise SystemExit(
                f"v2 config error: slot `{slot}` value must be one of "
                f"{sorted(_V2_FDD_SLOT_VALUES)} or empty; got '{v}'."
            )
        # _target on FDD is meaningless (no whole-disk floppy passthrough).
        if cfg[target].get(slot + _V2_TARGET_SUFFIX, "").strip():
            raise SystemExit(
                f"v2 config error: `{slot}_target` is not supported.  "
                "Floppy slots accept _media (file-level), not _target "
                "(whole-disk).  _media is Phase-1 deferred."
            )
        mv = cfg[target].get(slot + _V2_MEDIA_SUFFIX, "").strip()
        if mv:
            if not v:
                raise SystemExit(
                    f"v2 config error: `{slot}_media = {mv}` requires "
                    f"`{slot}` to declare a form-factor "
                    f"({sorted(_V2_FDD_SLOT_VALUES)})."
                )
            if ":" not in mv or not mv.split(":", 1)[1].startswith("/"):
                raise SystemExit(
                    f"v2 config error: `{slot}_media = {mv}` malformed — "
                    "expected `<host-disk-section>:/<absolute-path>`"
                )


# ---- v2: subcommand implementations ---------------------------------- #

def _v2_disk_backing(fields) -> tuple[str, str, bool]:
    """Return (mode, source, build_synthesize) for a v2 disk section.
       mode ∈ {'file','passthrough','synthesize','img'}  ('img' = an [IMG.*] guest image)
       source = path for file/passthrough, '' for synthesize
       build_synthesize = True iff this disk's bytes are constructed by
                          make-machine-dir.sh (only true for the .efi disk
                          in Phase 1)."""
    if fields.name.split(".", 1)[0].upper() == _IMG_HEAD:
        return "img", fields.get("image", "").strip(), False
    backing = fields.get("backing", "").strip().lower()
    build   = fields.get("build", "").strip().lower()
    image   = fields.get("image", "").strip()
    device  = fields.get("device", "").strip()
    if build == "synthesize":
        return "synthesize", "", True
    if backing == "file":
        if not image:
            raise SystemExit("v2 config error: backing=file requires image=<path>")
        return "file", image, False
    if backing == "passthrough":
        if not device:
            raise SystemExit("v2 config error: backing=passthrough requires device=<path>")
        return "passthrough", device, False
    raise SystemExit(
        "v2 config error: disk needs `backing = file|passthrough` or "
        "`build = synthesize`"
    )


def _v2_emit_qemu_our_disk(sec: str, kind: str, label: str, fields,
                           efi_disk: str) -> list[str]:
    """Our-side QEMU args for a single v2 disk.  The .efi disk is handled
    specially by qrun.sh (drive=maindisk), so we skip it here to preserve
    that wiring — v2 callers query instance-target separately."""
    if sec == efi_disk:
        return []
    mode, src, _synth = _v2_disk_backing(fields)
    if mode == "img":
        return []      # a guest image rides in the appliance's Data partition, not a QEMU drive
    if mode == "synthesize":
        # Non-.efi synthesized disk is post-Phase-1 (`.part.*` content seed).
        raise SystemExit(
            f"v2 config error: [{sec}] uses build=synthesize but is not "
            "the .efi disk.  Phase 1 only synthesizes the .efi disk; other "
            "disks must use backing=file or backing=passthrough."
        )
    drv = ["format=raw", f"file={_qflag(src)}", "if=none", f"id={label}"]
    if mode == "passthrough":
        drv.append("readonly=on")
    drv += ["cache=none", "aio=native"]
    if kind == "USB":
        return ["-drive", ",".join(drv),
                "-device", f"usb-storage,drive={label},bus=xhci.0,removable=on"]
    if kind == "IDE":
        # IDE primary master reserved for .efi disk by qrun.sh.  Non-.efi IDE
        # disks land on primary_slave on the host side; our EFI app routes
        # to the guest slot the instance declares.
        return ["-drive", ",".join(drv),
                "-device", f"ide-hd,drive={label},bus=ide.0,unit=1"]
    if kind == "NVME":
        return ["-drive", ",".join(drv),
                "-device", f"nvme,drive={label},serial={label}"]
    if kind == "AHCI":
        port = _ahci_port_alloc()
        head = ["-device", "ahci,id=ahci0"] if port == 0 else []
        return head + ["-drive", ",".join(drv),
                       "-device", f"ide-hd,drive={label},bus=ahci0.{port}"]
    raise SystemExit(f"v2 our-side emit: host kind '{kind}' not supported")


def _slot_disks(cfg, target_inst: str) -> list:
    """The disks that fill the guest's IDE slots whole, in slot order: [(slot, disk section, backing mode, file or device), …].
    What our app puts into an empty slot by itself (USB auto-mount) is not here: only an ini with a [host.*] scene has
    that, and only our app runs one."""
    inst, out = cfg[target_inst], []
    for slot in _V2_IDE_SLOT_LABELS:
        sec = inst.get(slot + _V2_TARGET_SUFFIX, "").strip()
        if inst.get(slot, "").strip().lower() != "hdd" or not sec:
            continue
        mode, src, _ = _v2_disk_backing(cfg[sec])
        out.append((slot, sec, mode, _img_baseline_path(cfg, sec) if mode == "img" else src))
    return out


# ---- v2 emit: /TOPOLOGY.INI / native QEMU / Bochs --------------------- #

# IDE slot → (bus, unit) for QEMU and (channel, master_or_slave) for Bochs.
# IDE slot → 86Box "board:dev" channel string.
_V2_IDE_86BOX = {
    "primary_master":   "0:0",
    "primary_slave":    "0:1",
    "secondary_master": "1:0",
    "secondary_slave":  "1:1",
}
# FDD form-factor → 86Box `fdd_NN_type` internal name (src/floppy/fdd.c):
# 525_2hd = 5.25" 1.2M, 35_2hd = 3.5" 1.44M, 35_2ed = 3.5" 2.88M.
_V2_FDD_86BOX_TYPE = {
    "5.25":   "525_2hd",
    "3.5_hd": "35_2hd",
    "3.5_ed": "35_2ed",
}


def _hdd_identity_lines(src: str, sec: str) -> list:
    """TOPOLOGY.INI identity of the disk behind `src` (an image file or a device):
    GPT → identity_gpt_disk (the header's disk GUID), else identity_mbr (the MBR
    disk signature at 0x1B8) — what bind_hdd_gpt_disk / bind_hdd_mbr match."""
    try:
        with open(src, "rb") as f:
            mbr = f.read(512)
            gpt = f.read(512)
    except OSError as e:
        raise SystemExit(f"v2 config error: [{sec}] in an HDD slot — cannot read {src} for its "
                         f"identity ({e}).  Build the disk first.")
    if len(mbr) < 512 or mbr[510:512] != b"\x55\xaa":
        raise SystemExit(f"v2 config error: [{sec}] in an HDD slot — {src} has no MBR, so it has no "
                         "identity a slot can name.")
    if mbr[0x1C2] == 0xEE and gpt[:8] == b"EFI PART":
        g = gpt[56:72]
        txt = (g[3::-1].hex() + "-" + g[5:3:-1].hex() + "-" + g[7:5:-1].hex() + "-" +
               g[8:10].hex() + "-" + g[10:16].hex()).upper()
        return [f"identity_gpt_disk = {txt}"]
    sig = struct.unpack_from("<I", mbr, 0x1B8)[0]
    # The first FAT partition's volume serial — the tie-breaker bind_hdd_mbr checks
    # when both sides have one (scan_disk_identity reads the same field), and the
    # whole identity of a disk whose MBR signature is 0 (FreeDOS's FD14LITE.img).
    volser = 0
    for e in range(4):
        ent = mbr[0x1BE + 16 * e: 0x1BE + 16 * (e + 1)]
        if ent[4] in (0x01, 0x04, 0x06, 0x0B, 0x0C, 0x0E):
            lba = struct.unpack_from("<I", ent, 8)[0]
            with open(src, "rb") as f:
                f.seek(lba * 512)
                vbr = f.read(512)
            volser = struct.unpack_from("<I", vbr, 0x43 if ent[4] in (0x0B, 0x0C) else 0x27)[0]
            break
    if sig == 0 and volser == 0:
        raise SystemExit(f"v2 config error: [{sec}] in an HDD slot — {src} has neither an MBR disk "
                         "signature nor a FAT volume serial, so nothing names it.")
    return [f"identity_mbr = {sig:08X}", f"identity_volser = {volser:08X}"]


def cmd_topology_ini_v2(cfg: configparser.ConfigParser) -> None:
    """Emit /TOPOLOGY.INI body from the target instance's flat topology
    keys.  Form-factor FDD vocab is converted to CMOS canonical (see
    _V2_FDD_CANONICAL).  Slot identity is preserved via `ide =` for IDE
    slots and the section name for FDD."""
    _efi, target = _v2_find_efi_disk(cfg)
    out: list[str] = []
    hdd_next = 0   # slots iterate primary_master first, so the C: image is hdd.0 (= 0x80)
    cd_next  = 0
    for slot, val in _v2_iter_slots(cfg, target):
        media_raw = cfg[target].get(slot + _V2_MEDIA_SUFFIX, "").strip()
        if slot in _V2_IDE_SLOT_KEYS:
            if val == "hdd":
                out.append(f"[hdd.{hdd_next}]")
                out.append(f"ide = {slot}")
                tv = cfg[target].get(slot + _V2_TARGET_SUFFIX, "").strip()
                if tv and tv.split(".", 1)[0].upper() == _IMG_HEAD:
                    # a whole image file in $OSA_POOL (DESIGN-GUEST-DISK.md)
                    out.append(f"image = {_img_file_name(tv)}")
                elif tv:
                    # A host disk (USB.x · AHCI.x · library disk) in an HDD slot is a
                    # PASSTHROUGH named by its identity — 2026-11-18 user: an HDD slot
                    # never auto-mounts, so `<slot>_target` must say which disk.
                    _mode, src, _synth = _v2_disk_backing(cfg[tv])
                    out.extend(_hdd_identity_lines(src, tv))
                out.append("")
                hdd_next += 1
            elif val == "cd":
                out.append(f"[cd.{cd_next}]")
                out.append(f"ide = {slot}")
                out.append(f"type = {cfg.cd_types.get((target, slot), 'cd')}")
                if media_raw:
                    out.append("image = " +
                               _v2_resolve_media_to_volume_ref(
                                   cfg, target, slot, media_raw))
                out.append("")
                cd_next += 1
        elif slot in _V2_FDD_SLOT_KEYS:
            canonical = _V2_FDD_CANONICAL.get(val)
            if not canonical:
                raise SystemExit(
                    f"v2 [{target}]: floppy value '{val}' not a valid "
                    f"form-factor (expected one of {sorted(_V2_FDD_SLOT_VALUES)})"
                )
            letter = "a" if slot == "floppy_a" else "b"
            out.append(f"[fdd.{letter}]")
            out.append(f"type = {canonical}")
            if media_raw:
                out.append("image = " +
                           _v2_resolve_media_to_volume_ref(
                               cfg, target, slot, media_raw))
            out.append("")
    # §usb-msc — disks on the guest's USB root ports, after the IDE ones · §virtio-blk — then the virtio-blk devices.
    for slot in list(_V2_USB_SLOT_KEYS) + list(_V2_VIRTIO_SLOT_KEYS):
        want = "hdd" if slot in _V2_VIRTIO_SLOT_KEYS else "storage"
        if cfg[target].get(slot, "").strip().lower() != want:
            continue
        tv = cfg[target].get(slot + _V2_TARGET_SUFFIX, "").strip()
        out.append(f"[hdd.{hdd_next}]")
        out.append(f"ide = {slot}")
        if tv.split(".", 1)[0].upper() == _IMG_HEAD:
            out.append(f"image = {_img_file_name(tv)}")
        else:
            _mode, src, _synth = _v2_disk_backing(cfg[tv])
            out.extend(_hdd_identity_lines(src, tv))
        out.append("")
        hdd_next += 1
    # §virtio-scsi — the virtio-scsi targets (HDD or CD).
    for slot in _V2_VSCSI_SLOT_KEYS:
        val = cfg[target].get(slot, "").strip().lower()
        if val == "hdd":
            tv = cfg[target].get(slot + _V2_TARGET_SUFFIX, "").strip()
            out.append(f"[hdd.{hdd_next}]")
            out.append(f"ide = {slot}")
            if tv.split(".", 1)[0].upper() == _IMG_HEAD:
                out.append(f"image = {_img_file_name(tv)}")
            else:
                _mode, src, _synth = _v2_disk_backing(cfg[tv])
                out.extend(_hdd_identity_lines(src, tv))
            out.append("")
            hdd_next += 1
        elif val == "cd":
            media_raw = cfg[target].get(slot + _V2_MEDIA_SUFFIX, "").strip()
            out.append(f"[cd.{cd_next}]")
            out.append(f"ide = {slot}")
            out.append(f"type = {cfg.cd_types.get((target, slot), 'cd')}")
            if media_raw:
                out.append("image = " + _v2_resolve_media_to_volume_ref(cfg, target, slot, media_raw))
            out.append("")
            cd_next += 1
    text = "\n".join(out).rstrip() + ("\n" if out else "")
    if text:
        sys.stdout.write(text)


# Slots that src/fs/topology.c::topology_set_defaults declares present at
# init time even when /TOPOLOGY.INI is silent.  Our hypervisor allocates
# the slot (possibly empty media) regardless of what the ini says; the
# Bochs and native QEMU baselines need to mirror that or the 3-way
# comparison runs against an asymmetric chassis (e.g. SeaBIOS / BIOS-bochs
# trying to boot CD with no responder on secondary master while our axis
# has one returning MEDIUM_NOT_PRESENT — divergent CDROM boot codes).
# `value` is the slot kind our default topology sets; emitter functions
# use it to choose the right empty-device shape (cdrom-empty etc.).
_V2_DEFAULT_TOPO_SLOTS = {
    "secondary_master": "cd",
}


def _v2_default_supplement(cfg, target_inst: str, bound_slots: set) -> list:
    """Return the list of (slot, default_kind) pairs that our hypervisor's
    topology_set_defaults() would add but the ini-driven bindings didn't
    cover.  Skip when the ini explicitly puts something else in the slot
    (e.g. `secondary_master = hdd` overrides the default CD).  Returned
    pairs need empty-media baseline entries to keep the 3-way chassis
    symmetric."""
    inst = cfg[target_inst]
    extras = []
    for slot, default_kind in _V2_DEFAULT_TOPO_SLOTS.items():
        if slot in bound_slots:
            continue
        ini_val = inst.get(slot, "").strip().lower()
        # ini blank → take the default.  ini matches the default kind → take
        # it (the ini just acknowledged what was already there).  Anything
        # else → user overrode the slot, don't supplement.
        if ini_val in ("", default_kind):
            extras.append((slot, default_kind))
    return extras


def _kvm_host_disk_toks(cfg: configparser.ConfigParser) -> list:
    """The KVM_HOST_DISKS tokens ("path[:usb][:discard]") of one config — cmd_kvm_host_disks:
    every non-.efi host disk backed by a file.  The pivot's
    host_disk_enumerate_kernel() registers each as a block device, then its
    auto-mount routing inserts them into guest slots per the meta TOPOLOGY /
    SETUP — exactly as our-side QEMU + the EFI app did.  The .efi disk is the
    main disk (OS_ADAPTER_DISK), emitted separately, so it is skipped here."""
    efi_disk, _target = _v2_find_efi_disk(cfg)
    toks: list[str] = []
    for sec, kind, _label in _v2_iter_disks(cfg):
        if sec == efi_disk:
            continue
        mode, src, _synth = _v2_disk_backing(cfg[sec])
        if mode in ("synthesize", "img"):
            # img: the VMM opens it from TOPOLOGY (`image =` under $OSA_POOL)
            continue
        name = cfg[sec].get(_LIB_DISK_MARK, "")
        if cfg[sec].get(_LIB_KIND_MARK, "") == "media":
            if not _asset_here(name):
                continue
            if os.path.isfile(src) and _gpt_partition_guid_canonical(src) != assets.guid(name):
                raise SystemExit(f"config.py: {src} was baked before its volume number was fixed — nothing in "
                                 f"it would be found.  Bake it again: make {src}")
        tok = f"{src}:usb" if kind == "USB" else src
        # :discard — a picker-only library disk whose inserted images take guest writes into a
        # per-run overlay; the VMM opens it read-only (DESIGN-MEDIA-LIBRARY.md §붙이는 규칙).
        if cfg[sec].get(_MEDIA_WRITES_MARK, "") == "discard":
            tok += ":discard"
        toks.append(tok)
    return toks



def _v2_86box_cdrom(n: int, channel: str, image_path, dvd: bool = False) -> list:
    """86Box `[Floppy and CD-ROM drives]` cdrom_NN entry: a sound-enabled ATAPI
    CD on the given IDE channel (generic 86cd drive · 86dvd for one that reads DVDs).  image_path=None →
    empty tray (the drive exists but no medium is loaded).

    `no_check = 1` disables 86Box's "Use EDC/ECC emulation" — its strict
    per-sector EDC + Reed-Solomon ECC verification (cdrom.c cdrom_is_sector_good;
    a failing sector is zeroed and read_data returns -1).  Rip images routinely
    carry imperfect ECC parity (the 2048-byte user data is intact, but the
    error-correction redundancy isn't perfectly regenerated), so with the check
    ON 86Box rejects those sectors and the guest's directory read truncates
    mid-listing (koumei.cue: 235 files → 46).  Real drives, our emulator, native
    QEMU and Bochs none of them strict-verify ECC, so disabling it here is what
    keeps 86Box reading the same bytes as the other three oracle axes."""
    lines = [
        f"cdrom_{n:02d}_parameters = 1, atapi",
        # 32x — period-appropriate for the mid/late-90s top-end PC we target
        # (the old default was an arbitrary 8x).  Note: CD-DA audio still stutters
        # under 86Box here, but that is 86Box running below real-time (~70%) on
        # the dev-box, NOT the drive speed — a cycle-accurate-emulator limitation,
        # not something the read speed fixes.
        f"cdrom_{n:02d}_speed = 32",
        # OSA_86BOX_CD_TYPE=<86Box internal name> (e.g. mitsumi_4820t) picks a real
        # drive model; OSA_86BOX_CD_EDC=1 turns the EDC check back ON — a disc whose
        # copy protection reads deliberately bad sectors (SafeDisc: DH4PK) needs the
        # drive to FAIL them, which no_check = 1 hides (our side: §cd-edc).
        f"cdrom_{n:02d}_type = {os.environ.get('OSA_86BOX_CD_TYPE') or ('86dvd' if dvd else '86cd')}",
        f"cdrom_{n:02d}_no_check = {0 if os.environ.get('OSA_86BOX_CD_EDC') == '1' else 1}",
        f"cdrom_{n:02d}_ide_channel = {channel}",
    ]
    if image_path:
        lines.append(f"cdrom_{n:02d}_image_path = {image_path}")
    return lines


def _v2_86box_hdd_geometry(total: int, what: str) -> tuple:
    """(spt, heads, cylinders) for an 86Box `hdd_NN_parameters` line.

    86Box sizes a disk as C*H*S (hdd_image.c) — there is no separate LBA count
    the way our IDENTIFY carries one — so a geometry that does not divide the
    image hides its tail from the guest.  An installer-made FAT disk (mformat,
    mkdosfs) usually runs to the last sector, and 63-sector tracks never divide
    a power-of-two image.  So: 16/63 when it divides (what our IDENTIFY says),
    else the largest exact device-shaped split (heads <= 16, spt <= 63,
    cylinders <= 16383), and only if none exists 16/63 truncated, said aloud."""
    if total % (16 * 63) == 0 and total // (16 * 63) <= 16383:
        return 63, 16, total // (16 * 63)
    for spt in range(63, 0, -1):
        for hpc in range(16, 0, -1):
            if total % (spt * hpc) == 0 and total // (spt * hpc) <= 16383:
                return spt, hpc, total // (spt * hpc)
    cyls = min(total // (16 * 63), 16383)
    sys.stderr.write(
        f"config.py 86box-devices: WARNING — {what}: {total} sectors has no "
        f"exact C/H/S; 86Box sees {cyls * 16 * 63} (tail hidden).\n")
    return 63, 16, cyls


def cmd_86box_devices(path: str) -> None:
    ini_axes.common(resolve(path, "86box"), "86box")
    cfg = _load(path, "86box")
    _v2_validate(cfg)
    cmd_86box_devices_v2(cfg)


def cmd_86box_devices_v2(cfg: configparser.ConfigParser) -> None:
    """Emit the 86Box `[Floppy and CD-ROM drives]` section mirroring the ini's
    device topology (the 4th oracle axis, parallel to bochs-devices / qemu
    native).  86run.sh emits the boot HDD (Primary Master 0:0) with geometry;
    here we place the FLOPPY + CD drives on their ini-declared 86Box channels so
    the oracle chassis matches the guest's exactly.

    A CD slot without media emits an empty tray.  Media (a file *inside* an asset, e.g.
    koumei.cue) has no host-file form 86Box can mount, so it is emitted as a
    trailing `#media: cdrom_NN <host_image> <inner_path>` manifest line for
    86run.sh to extract to a host cue/iso and wire into cdrom_NN_image_path."""
    efi_disk, target = _v2_find_efi_disk(cfg)
    fdd_lines: list = []
    cd_lines:  list = []
    media_manifest: list = []
    fdd_n = 0
    cd_n  = 0
    hdd_n = 1                       # hdd_01 = the guest's C: — 86run.sh attaches it
    hdd_manifest: list = []
    bound_slots: set = set()

    # Pass 1 — whole disks in the IDE slots.
    for slot, host_sec, _mode, src in _slot_disks(cfg, target):
        bound_slots.add(slot)
        if slot == "primary_master" and _mode == "img":
            continue        # the C: image: 86run.sh attaches it with the BPB-derived C/H/S
        # Extra whole-disk HDD (e.g. the guest kit on primary_slave).
        # 86Box's disks live in [Hard disks], not in the section printed
        # here, so it goes out as a `#hdd:` manifest line for 86run.sh to
        # place.  Only a file can be attached — 86Box opens image files.
        if _mode not in ("file", "img"):
            sys.stderr.write(
                f"config.py 86box-devices: WARNING — extra HDD slot "
                f"'{slot}' ([{host_sec}]) is backing={_mode}; 86Box "
                "attaches image files only — not mirrored.\n")
            continue
        hdd_n += 1
        path = os.path.abspath(src)
        tag = "#hdd:"
        # The section's `state =` overlay (a USB library disk's .osad
        # delta) is what the guest actually sees on our axis — a game
        # installed to E: lives only there.  Expand it and mark the
        # line `#hdd-cow:` so 86run.sh attaches a session-private copy
        # (86Box writes to the disk; the expanded file is a shared cache).
        state = cfg[host_sec].get("state", "").strip()
        if _mode == "img":
            # an [IMG.*] guest disk: the master's expansion (or a blank) is a
            # shared file — 86Box writes, so it gets a session copy too.
            tag = "#hdd-cow:"
        elif state:
            r = subprocess.run(["tools/osad.py", "path", state],
                               capture_output=True, text=True)
            if r.returncode != 0 or not r.stdout.strip():
                sys.stderr.write(
                    f"config.py 86box-devices: cannot expand state "
                    f"'{state}' ([{host_sec}]): {r.stderr.strip()}\n")
                sys.exit(1)
            path = os.path.abspath(r.stdout.strip())
            tag = "#hdd-cow:"
        spt, hpc, cyls = _v2_86box_hdd_geometry(
            os.path.getsize(path) // 512, f"{slot} ([{host_sec}])")
        hdd_manifest.append(
            f"{tag} hdd_{hdd_n:02d} {_V2_IDE_86BOX[slot]} "
            f"{spt} {hpc} {cyls} {path}")

    # Pass 2 — the CD slots: empty tray + record any
    # `_media` pre-insert for 86run.sh to extract from its host volume.
    for slot in _V2_IDE_SLOT_LABELS:
        if cfg[target].get(slot, "").strip().lower() != "cd":
            continue
        if slot in bound_slots:
            continue
        bound_slots.add(slot)
        cd_n += 1
        cd_lines += _v2_86box_cdrom(cd_n, _V2_IDE_86BOX[slot], None, (target, slot) in cfg.cd_types)
        media_raw = cfg[target].get(slot + _V2_MEDIA_SUFFIX, "").strip()
        if media_raw:
            host_img, inner = _v2_resolve_media_to_host_file(
                cfg, target, slot, media_raw)
            media_manifest.append(
                f"#media: cdrom_{cd_n:02d} {host_img} {inner}")

    # Floppy DRIVES the topology declares but leaves unbound → empty drive at
    # the declared form factor (the Setup picker inserts media at runtime; the
    # guest CMOS still needs the drive type).
    for slot in ("floppy_a", "floppy_b"):
        if slot in bound_slots:
            continue
        val = cfg[target].get(slot, "").strip().lower()
        btype = _V2_FDD_86BOX_TYPE.get(val)
        if not btype:
            continue
        fdd_n += 1
        fdd_lines.append(f"fdd_{fdd_n:02d}_type = {btype}")
        # ★A `<slot>_media` pre-insert on a FLOPPY got dropped here until
        # 2026-08-22: the drive was emitted at the right form factor and the
        # medium silently vanished, so the ini said "driver disk in A:" and the
        # oracle came up with an empty drive.  A missing medium looks exactly
        # like a device defect from inside the guest
        # ([[feedback_a_missing_medium_looks_like_a_device_defect]]) — measured
        # on install-kor-cirrus-nic.ini, where Win95's driver search found
        # nothing on the 86Box axis while our axis had the disk.
        # Same manifest mechanism as the CD: the medium lives INSIDE a host
        # volume, so 86run.sh extracts it and wires fdd_NN_fn.
        media_raw = cfg[target].get(slot + _V2_MEDIA_SUFFIX, "").strip()
        if media_raw:
            host_img, inner = _v2_resolve_media_to_host_file(
                cfg, target, slot, media_raw)
            media_manifest.append(
                f"#media: fdd_{fdd_n:02d} {host_img} {inner}")

    # Default topology supplement — empty CD on secondary master when the ini is
    # silent (keeps the 4-way chassis symmetric with our hypervisor defaults).
    for slot, kind in _v2_default_supplement(cfg, target, bound_slots):
        if kind != "cd":
            continue
        cd_n += 1
        cd_lines += _v2_86box_cdrom(cd_n, _V2_IDE_86BOX[slot], None, (target, slot) in cfg.cd_types)

    print("\n".join(["[Floppy and CD-ROM drives]"] + fdd_lines + cd_lines))
    for line in media_manifest + hdd_manifest:
        print(line)


def _asset_file_of(img: str) -> str:
    """The asset whose folder the file `img` lies in ("" = none)."""
    for name in assets.names():
        for d in (f"{LIB_DIR}/{name}/", assets.folder(name) + "/"):
            if img.startswith(d):
                return name
    return ""


def cmd_lib_copies(path: str, raw: bool = False) -> None:
    """Image paths of the library disks a run must COPY (reset at open — tools/run-lib-disks.sh):
    the kind = guest ones, which a guest slot writes directly (`raw` = and the disk images inside an asset's folder).  kind = media disks are attached
    as they are (DESIGN-MEDIA-LIBRARY.md §붙이는 규칙 Ⓐ)."""
    cfg = _load(path)
    _v2_validate(cfg)
    seen: set[str] = set()
    for c in [cfg] + _install_machine_cfgs(cfg):        # and its [install] machines'
        for sec, _kind, _label in _v2_iter_disks(c):
            f = c[sec]
            img = f.get("image", "").strip()
            # an asset's own disk image attached as a whole disk (freedos' FD14LITE.img — a guest used to write into it)
            if (raw and _kind != _IMG_HEAD and img.endswith(".img") and _asset_file_of(img)) or (f.get(_LIB_DISK_MARK, "") and f.get(_LIB_KIND_MARK, "") != "media"):
                if img not in seen:
                    seen.add(img)
                    print(img)


def cmd_lib_states(path: str) -> None:
    """`<library image> <state .osad>` per kind = guest library disk that carries a saved
    state (§master-delta) — tools/run-lib-disks.sh."""
    cfg = _load(path)
    _v2_validate(cfg)
    seen: set[str] = set()
    for c in [cfg] + _install_machine_cfgs(cfg):        # and its [install] machines'
        for sec, _kind, _label in _v2_iter_disks(c):
            f = c[sec]
            st = f.get(_LIB_STATE_MARK, "")
            img = f.get("image", "").strip()
            if st and img not in seen:
                seen.add(img)
                print(img, st)


def cmd_instance_target(path: str) -> None:
    """Two-line output: .efi disk section name, then target instance ref."""
    cfg = _load(path)
    _v2_validate(cfg)
    efi_disk, target = _v2_find_efi_disk(cfg)
    print(efi_disk)
    print(target)


# /SETUP.INI 의 multi-section 레이아웃 — setup_cfg.c::cb 가 파싱하는 것과
# 1:1.  각 항목 = (instance key in our v2 ini, runtime section, runtime key,
# value transform).  Boolean 은 `on`/`off` 로, 정수는 verbatim, 텍스트 enum
# (pcspk_backend / debug_output) 도 verbatim 으로 emit.
_V2_SETUP_LAYOUT = [
    # (v2_key,                 section,    runtime_key,        kind)
    ("ram_mb",                 "system",   "ram_mb",           "int"),
    # 어느 «머신» 인가 — `90s` (기본, 제품 머신) | `p65up5` (계측 머신).  하나를
    # 고르면 시스템 ROM · NVRAM 소유자 · APM SMI 게이트가 함께 따라온다
    # (docs/device/DESIGN-MACHINE.md, src/guest/machine.h 의 표가 원장).
    ("machine",                "system",   "machine",          "str"),
    # 옛 철자.  `system_bios = real` 은 `machine = p65up5` 와 같은 뜻이다 —
    # 그때도 펌웨어만 바꾸는 스위치가 아니었다(CMOS 시더도 물러났다).  둘을 같이
    # 쓰는 것은 _v2_validate 가 막는다.
    ("system_bios",            "system",   "bios",             "str"),
    # Guest CPU identity: `pentium2` (default) | `pentiumpro`.  The ini names the
    # PART and each axis translates it — our app swaps its CPUID table,
    # tools/86run.sh maps it to 86Box's cpu_family.  Exists because CPU is the
    # biggest thing that used to differ between the axes WITHOUT the ini saying
    # so (docs/platform/DESIGN-86BOX-SNAPSHOT.md §D6).
    ("cpu_model",              "system",   "cpu_model",        "str"),
    # Core clock of that part, MHz (0/absent = its top bin: PII 300 · PPro 200).
    # Our app scales the guest TSC to it; tools/86run.sh sets 86Box's cpu_speed
    # from it (docs/cpu/DESIGN-GUEST-TSC.md).
    ("cpu_mhz",                "system",   "cpu_mhz",          "int"),
    ("usb_auto_mount",         "storage",  "usb_auto_mount",   "bool"),
    ("usb_auto_floppy",        "storage",  "usb_auto_floppy",  "bool"),
    ("usb_auto_cd",            "storage",  "usb_auto_cd",      "bool"),
    # Where snapshots / captures go (an absolute host path; absent = the machine folder's
    # SNAPSHOT/ · SCREENSHOT/ — docs/platform/DESIGN-INSTALL-LAYOUT.md).
    ("snapshot_dir",           "storage",  "snapshot_dir",     "str"),
    ("capture_dir",            "storage",  "capture_dir",      "str"),
    # COM/LPT port presence — the CHASSIS, not a connected device.  Both axes
    # read these: our app instantiates (or does not) the ports, tools/86run.sh
    # maps them to 86Box's serial1/serial2/lpt1_enabled.  Default OFF until the
    # W83877F Super I/O lands — docs/device/DESIGN-SERIAL-LPT.md §4.1.
    ("serial_enabled",         "ports",    "serial_enabled",   "bool"),
    ("parallel_enabled",       "ports",    "parallel_enabled", "bool"),
    ("usb_printer",            "ports",    "usb_printer",      "bool"),
    # §usb-ctl — Onboard USB (the SeaBIOS board turns the PIIX3 UHCI function on).
    ("usb_controller",         "ports",    "usb_controller",   "bool"),
    # §usb-hid — none | keyboard | mouse on root port 1 / 2 (DESIGN-P4-CLASS U4).
    ("usb_port1",              "ports",    "usb_port1",        "str"),
    ("usb_port2",              "ports",    "usb_port2",        "str"),
    ("usb_port3",              "ports",    "usb_port3",        "str"),
    ("usb_port4",              "ports",    "usb_port4",        "str"),
    # §in-sink — the host keyboard / mouse on that port ("vvvv:pppp:<name>", empty = (auto)).
    ("usb_port1_device",       "ports",    "usb_port1_device", "str"),
    ("usb_port2_device",       "ports",    "usb_port2_device", "str"),
    ("usb_port3_device",       "ports",    "usb_port3_device", "str"),
    ("usb_port4_device",       "ports",    "usb_port4_device", "str"),
    # §7A E1 — the USB 2.0 PCI card (VT6212) and its four root ports (Setup ports 5-8).
    ("usb2_card",              "ports",    "usb2_card",        "bool"),
    # §virtio — the paravirt devices on a PCI board (docs/device/DESIGN-PARAVIRT-DEVICES.md).  Ours only — 86Box has
    # none; the QEMU axis is their reference.  V0: the entropy device.
    ("virtio_rng",             "ports",    "virtio_rng",       "bool"),
    # §virtio-opt — Machine ▶ Board & BIOS ▶ VirtIO: the switch the devices above / virtio_blkN / nic `virtio_net` need.
    ("virtio",                 "ports",    "virtio",           "bool"),
    # §stor-ctl — Machine ▶ Storage Controllers: the board's IDE channels (both | primary | off) and the VirtIO drive
    # counts (0–4 · 0 = none).  A drive at a position these leave out waits there, unseen.
    ("onboard_ide",            "ports",    "onboard_ide",      "str"),
    ("virtio_blk",             "ports",    "virtio_blk",       "str"),
    ("virtio_scsi",            "ports",    "virtio_scsi",      "str"),
    # §v4 IVSHMEM (DESIGN-PARAVIRT-DEVICES V4) — off | plain | doorbell · size MB · /dev/shm name · server socket · vectors
    ("ivshmem",                "ports",    "ivshmem",          "str"),
    ("ivshmem_mode",           "ports",    "ivshmem_mode",     "str"),
    ("ivshmem_size",           "ports",    "ivshmem_size",     "str"),
    ("ivshmem_vectors",        "ports",    "ivshmem_vectors",  "str"),
    ("ivshmem_name",           "ports",    "ivshmem_name",     "str"),
    ("ivshmem_server",         "ports",    "ivshmem_server",   "str"),
    # §v5 vhost-user (DESIGN-PARAVIRT-DEVICES V5) — device type (blk | fs | scsi | … | id) · backend socket · virtio-fs tag
    ("vhost_user1",            "ports",    "vhost_user1",        "str"),
    ("vhost_user1_socket",     "ports",    "vhost_user1_socket", "str"),
    ("vhost_user1_tag",        "ports",    "vhost_user1_tag",    "str"),
    ("vhost_user2",            "ports",    "vhost_user2",        "str"),
    ("vhost_user2_socket",     "ports",    "vhost_user2_socket", "str"),
    ("vhost_user2_tag",        "ports",    "vhost_user2_tag",    "str"),
    ("usb_port5",              "ports",    "usb_port5",        "str"),
    ("usb_port6",              "ports",    "usb_port6",        "str"),
    ("usb_port7",              "ports",    "usb_port7",        "str"),
    ("usb_port8",              "ports",    "usb_port8",        "str"),
    ("usb_port5_device",       "ports",    "usb_port5_device", "str"),
    ("usb_port6_device",       "ports",    "usb_port6_device", "str"),
    ("usb_port7_device",       "ports",    "usb_port7_device", "str"),
    ("usb_port8_device",       "ports",    "usb_port8_device", "str"),
    # PS/2 mouse report rate: `auto` (default — 200/s unless moving makes the guest
    # poll retrace, then the guest's rate · setup_cfg.h §mouse-auto) | `guest` (the
    # 0xF3 rate, as real hardware) | 10·20·40·60·80·100·200 (forced).  A feel option, ours only — 86Box has no
    # counterpart, so an oracle comparison of mouse timing must leave it unset.
    ("mouse_rate",             "ports",    "mouse_rate",       "str"),
    ("pcspk_enabled",          "audio",    "pcspk_enabled",    "bool"),
    ("pcspk_backend",          "audio",    "pcspk_backend",    "str"),
    # Main ▶ Execution Engine ▶ Hypervisor APIC — auto (= on) | on | off.  The Windows box runner's
    # §whpx-split; XP machines are off (DESIGN-WINDOWS-PORT 1② · 사용자 12-15).  Linux ignores it.
    ("hv_apic",                "execution", "hv_apic",         "str"),
    # §ct5880 — the board's own sound chip (i845: CT5880) · default on · its jacks → host capture devices.
    ("onboard_audio",          "audio",    "onboard_audio",    "bool"),
    ("onboard_mic_in",         "audio",    "onboard_mic_in",   "str"),
    ("onboard_line_in",        "audio",    "onboard_line_in",  "str"),
    ("overscan",               "video",    "overscan",         "bool"),
    # A file on the app partition (seed it with meta_seed); 86run.sh gives 86Box the same file.
    ("monitor_edid",           "video",    "monitor_edid",     "str"),
    # §refresh — 60 (default) | 70 | 75 | bios: the refresh the board ships set
    # up for (setup_cfg.h).  Ours only; the real ROM's POST clears it, so the
    # 86Box axis is unaffected and needs no mapping.
    ("monitor_refresh",        "video",    "monitor_refresh",  "str"),
    # The host monitor guest Monitor-2 is shown on (Main ▶ Host Displays) — with a
    # second video card (`video2`) and a second host output, card 2's picture goes there
    # (§dual-head).  A connector name (`Virtual-2`, `HDMI-A-1`) or a monitor name.
    ("monitor2_host",          "monitor2", "host",             "str"),
    ("post_dwell_sec",         "boot",     "post_dwell_sec",   "int"),
    # §post-period — hide (default) | show: our POST on a period-BIOS machine (setup_cfg.h).
    ("post_with_period_bios",  "boot",     "post_with_period_bios", "str"),
    ("dbgport_e9_enabled",     "debug",    "port_e9",          "bool"),
    ("dbgport_402_enabled",    "debug",    "port_402",         "bool"),
    ("debug_output",           "debug",    "output",           "str"),
    # 86Box Unit Tester — guest-visible screen-verification device.  Opt-in:
    # it carries a guest-reachable "exit the emulator" command, so a product
    # build must not have it on.  See src/guest/debug/unittester.h.
    ("unittester",             "debug",    "unittester",       "bool"),
    # Tools ▶ Input & Output Macro ▶ Run Macros (docs/host/DESIGN-MACRO.md) — on by default.
    ("macro_enabled",          "macro",    "enabled",          "bool"),
]


# ------------------------------------------------------------------ #
# Devices — tools/devspec.py (docs/host/DESIGN-SETUP-LAYOUT.md §2)    #
# ------------------------------------------------------------------ #

def _dev_machine(sec) -> "devspec.Machine":
    """The machine an instance section builds — decides its slot list."""
    name = sec.get("machine", "").split(";")[0].strip().lower()
    if not name and sec.get("system_bios", "").split(";")[0].strip().lower() in ("real", "rom"):
        name = "p65up5"
    m = devspec.machine(name or "90s")
    if m is None:
        raise SystemExit(f"v2 config error: machine '{name}' is not in tools/devspec.py")
    return m


def _dev_val(sec, key: str) -> str:
    return sec[key].split(";")[0].strip()


def _dev_resolve(sec_name: str, sec) -> tuple[set, list]:
    """Check the instance's device keys and resolve them against the catalog.

    Returns (keys this section uses for devices, resolved) where resolved is
    [(slot, device, [(option, value_spelling), ...]), ...] for every slot of the
    machine — absent keys at their defaults.  Raises on anything the C side would
    refuse (devcfg_stage_apply), so a bad ini dies at build time, not at boot."""
    m = _dev_machine(sec)
    used, picked = set(), {}
    for sl in m.slots:
        if sl.name in sec:
            used.add(sl.name)
            dn = _dev_val(sec, sl.name).lower()
            d = None if dn == "none" else devspec.device(dn)
            if dn != "none" and (d is None or d.cls != sl.cls or (d.bus and d.bus != m.bus)):
                ok = sorted(x.name for x in devspec.DEVICES
                            if x.cls == sl.cls and (not x.bus or x.bus == m.bus))
                raise SystemExit(f"v2 config error: [{sec_name}] {sl.name} = {dn}: not a "
                                 f"{devspec.SLOT_CLASSES[sl.cls]} — one of none, {', '.join(ok)}")
            picked[sl.name] = d
        else:
            picked[sl.name] = None if sl.default == "none" else devspec.device(sl.default)
    groups = {}
    for sl in m.slots:
        d = picked[sl.name]
        if d and d.group:
            if d.group in groups:
                raise SystemExit(f"v2 config error: [{sec_name}] {groups[d.group]} and {sl.name}: "
                                 f"only one {d.group} card can be fitted")
            groups[d.group] = sl.name
    resolved = []
    for sl in m.slots:
        d = picked[sl.name]
        opts = []
        for o in (d.options if d else ()):
            k = f"{sl.name}_{o.name}"
            v = o.default
            if k in sec:
                used.add(k)
                v = _dev_val(sec, k)
                if o.choices and not devspec.choice_of(o, v):
                    raise SystemExit(f"v2 config error: [{sec_name}] {k} = {v}: one of "
                                     f"{', '.join(c.ini for c in o.choices)}")
                if not o.choices and len(v) >= o.text_len:
                    raise SystemExit(f"v2 config error: [{sec_name}] {k}: longer than {o.text_len - 1}")
                if o.choices:
                    v = devspec.choice_of(o, v).ini
            opts.append((o.name, v))
        resolved.append((sl.name, d.name if d else "none", opts))
    # option keys of a slot whose device does not have them
    for k in sec:
        if k in used:
            continue
        for sl in m.slots:
            if k.startswith(sl.name + "_"):
                d = picked[sl.name]
                raise SystemExit(f"v2 config error: [{sec_name}] {k}: "
                                 f"{d.name if d else 'an empty ' + sl.name} has no option "
                                 f"`{k[len(sl.name) + 1:]}`")
    return used, resolved


def _machine_check(sec_name: str, sec) -> None:
    """What the machine's socket / board takes (tools/devspec.py Machine.cpus · ram_mb)."""
    m = _dev_machine(sec)
    if "cpu_model" in sec:
        c = _dev_val(sec, "cpu_model").lower()
        c = {"default": "pentium2", "ppro": "pentiumpro"}.get(c, c)
        if c not in m.cpus:
            # OSA_CPU_ANY=1 — experiment-only: put any CPU model on any board to split «board vs CPU
            # model» in a measurement (DESIGN-P4-CLASS §10 A-OS · 11-29).  Not a product combination.
            if os.environ.get("OSA_CPU_ANY") == "1":
                print(f"config.py: ★OSA_CPU_ANY — [{sec_name}] cpu_model = {c} on machine {m.name} "
                      f"(takes {', '.join(m.cpus)}) — experiment only", file=sys.stderr)
            else:
                raise SystemExit(f"v2 config error: [{sec_name}] cpu_model = {c}: machine {m.name} "
                                 f"takes {', '.join(m.cpus)}")
    if "ram_mb" in sec:
        try:
            mb = int(_dev_val(sec, "ram_mb"))
        except ValueError:
            mb = -1
        if mb not in m.ram_mb:
            raise SystemExit(f"v2 config error: [{sec_name}] ram_mb = {_dev_val(sec, 'ram_mb')}: machine "
                             f"{m.name} offers {', '.join(str(x) for x in m.ram_mb)}")


def cmd_devices(path: str) -> None:
    """Every slot of the target instance, resolved (defaults filled in):
    `<slot> = <device>` then `<slot>_<option> = <value>` — what 86run.sh and other
    axes translate from, so none of them re-derives the defaults."""
    cfg = _load(path)
    _v2_validate(cfg)
    _efi, target = _v2_find_efi_disk(cfg)
    _used, resolved = _dev_resolve(target, cfg[target])
    for slot, dev, opts in resolved:
        print(f"{slot} = {dev}")
        for o, v in opts:
            print(f"{slot}_{o} = {v}")


def cmd_setup_ini(path: str) -> None:
    """Emit /SETUP.INI body from the target instance.  Layout (sections +
    runtime key names + value forms) mirrors setup_cfg_save() so the
    install-time seed parses cleanly via setup_cfg_load (= same parser
    runtime uses at Save & Exit).  Keys absent from instance fall through
    to setup_cfg_set_defaults() at boot."""
    cfg = _load(path)
    _v2_validate(cfg)
    _efi, target = _v2_find_efi_disk(cfg)
    sec = cfg[target]

    # Group by section, preserving the layout order so generated /SETUP.INI
    # matches setup_cfg_save's textual order (helps eyeball diffing).
    by_section: dict[str, list[tuple[str, str]]] = {}
    for v2_key, section, rt_key, kind in _V2_SETUP_LAYOUT:
        if v2_key not in sec:
            continue
        raw = sec[v2_key].strip()
        if kind == "bool":
            v = "on" if raw.lower() in ("true", "1", "yes", "on") else "off"
        else:
            v = raw    # int or str — pass through, runtime parser validates
        by_section.setdefault(section, []).append((rt_key, v))

    dev_keys, _ = _dev_resolve(target, sec)
    dev_lines = [(k, _dev_val(sec, k)) for k in sec if k in dev_keys]

    if not by_section and not dev_lines:
        return     # nothing to seed — runtime defaults apply

    out: list[str] = []
    # Order sections by first occurrence in _V2_SETUP_LAYOUT.
    section_order: list[str] = []
    for _, s, _, _ in _V2_SETUP_LAYOUT:
        if s in by_section and s not in section_order:
            section_order.append(s)
    for s in section_order:
        out.append(f"[{s}]")
        for rt_key, v in by_section[s]:
            out.append(f"{rt_key} = {v}")
        out.append("")
    if dev_lines:
        # Same spelling as the ini — devcfg.c reads `<slot>` / `<slot>_<option>`.
        out.append("[devices]")
        out += [f"{k} = {v}" for k, v in dev_lines]
        out.append("")
    sys.stdout.write("\n".join(out))


# ================================================================== #
# resolve · check (docs/oracle/DESIGN-EXPERIMENT-INI.md §푸는 코드 하나) #
# ================================================================== #

_ALL_DRIVE_SLOTS = (*_V2_IDE_SLOT_LABELS, "floppy_a", "floppy_b", *_V2_USB_SLOT_KEYS, *_V2_VIRTIO_SLOT_KEYS,
                    *_V2_VSCSI_SLOT_KEYS)


def _need(missing: list, what: str, path: str, get: str) -> None:
    if not any(m["path"] == path for m in missing):
        missing.append({"what": what, "path": path, "get": get})


def resolve(path: str, axis: str = "") -> dict:
    """The guest PC an ini describes, with this computer's real files.  Drives by slot — `content` is one of
    {disk} (→ disks) · {asset} = the whole baked disk · {asset, file, ref} = one file of it · {file} · {meta} — and
    `missing` = what is not here, with how to get it.  A drive our app would fill by itself (auto-mount) is `auto`."""
    cfg = _load(path, axis)
    _v2_validate(cfg)
    efi, target = _v2_find_efi_disk(cfg)
    inst = cfg[target]
    slot_keys = _v2_slot_keys_all()
    dev_keys, devs = _dev_resolve(target, inst)
    missing: list = []

    disks, used = {}, {}
    for sec, kind, lab in _v2_iter_disks(cfg):
        f = cfg[sec]
        if sec == efi:
            continue
        if kind == _IMG_HEAD:
            img = f.get("image", "").strip()
            disks[lab] = {"run_name": _img_file_name(sec), "flat": _img_baseline_path(cfg, sec),
                          **({"image": os.path.abspath(img)} if img else
                             {"size_mb": int(f["size_mb"]), "blank_style": f.get("blank_style", "partitioned").strip()})}
            if img and not os.path.isfile(img):
                _need(missing, f"disk {lab}", os.path.abspath(img),
                      "a machine installed on the maintainer's computer — make your own: run its install ini, then "
                      "tools/promote-master.sh" if img.startswith("experiments/masters/") else "the ini's header says what makes it")
            used[sec] = {"disk": lab}
        elif f.get(_LIB_DISK_MARK, ""):
            used[sec] = {"asset": f[_LIB_DISK_MARK]}
        else:
            mode, src, _ = _v2_disk_backing(f)
            a = _asset_file_of(src)
            used[sec] = {"file": os.path.abspath(src), **({"asset": a} if a else {})}
            if mode == "file" and not os.path.isfile(src):
                _need(missing, sec, os.path.abspath(src),
                      assets.how_to_get(a, src.split(f"/{a}/", 1)[-1]) if a else "the ini's header says what makes it")

    drives, bound = {}, set()
    for slot in _ALL_DRIVE_SLOTS:
        kind = inst.get(slot, "").strip().lower()
        if not kind or (slot in _V2_USB_SLOT_KEYS and kind != "storage"):
            continue
        d = drives[slot] = {"kind": kind, "content": None}
        tv, mv = (inst.get(slot + x, "").strip() for x in (_V2_TARGET_SUFFIX, _V2_MEDIA_SUFFIX))
        if tv:
            d["content"] = used[tv]
            bound.add(tv)
        elif mv.startswith("meta:"):
            d["content"] = {"meta": mv[5:]}
        elif mv:
            sec, _, p = (x.strip() for x in mv.partition(":"))
            bound.add(sec)
            name = cfg[sec].get(_LIB_DISK_MARK, "") if sec in cfg else ""
            if name:
                d["content"] = {"asset": name, "file": assets.folder(name) + p, "ref": f"gpt:{assets.guid(name)}:{p}"}
                if not os.path.isfile(d["content"]["file"]):
                    _need(missing, f"asset {name}", d["content"]["file"], assets.how_to_get(name, p))
            else:
                d["content"] = {**used.get(sec, {}), "inside": p}

    ass = {}
    for sec, _kind, _lab in _v2_iter_disks(cfg):
        name = cfg[sec].get(_LIB_DISK_MARK, "")
        if not name:
            continue
        k = assets.kind(name)
        ass[name] = {"kind": k, "folder": assets.folder(name), "guid": assets.guid(name) if k == "media" else None,
                     "label": assets.label(name), "image": os.path.abspath(cfg[sec]["image"]),
                     "state": os.path.abspath(cfg[sec][_LIB_STATE_MARK]) if cfg[sec].get(_LIB_STATE_MARK) else None}
        st = ass[name]["state"]
        if st and not os.path.isfile(st):
            _need(missing, f"asset {name}: saved state", st, "goes with the installed machine above")
        if k == "guest" and not os.path.isdir(ass[name]["folder"]):
            _need(missing, f"asset {name}", ass[name]["folder"], assets.how_to_get(name))
    skip = slot_keys | dev_keys
    x = cfg["experiment"]
    return {
        "ini": path, "schema": x["schema"].strip(), "name": x.get("name", "").strip(),
        "description": x.get("description", "").strip(),
        "machine": {"cpu_model": _dev_machine(inst).cpus[0],
                    **{k: v.strip() for k, v in inst.items()
                       if (k not in skip or k in _V2_USB_SLOT_KEYS) and k not in _V2_COMPILE_KEYS},
                    **getattr(cfg, "v3_words", {})},
        "devices": {s: {"device": d, "options": dict(o)} for s, d, o in devs},
        "drives": drives, "disks": disks, "assets": ass,
        "picker": [cfg[s][_LIB_DISK_MARK] for s in used if cfg[s].get(_LIB_KIND_MARK, "") == "media"],
        "host": {**{k: v.strip() for k, v in cfg["host"].items()}, "scene": getattr(cfg, "v3_scene", []),
                 "disks": [{"section": s, **c} for s, c in used.items() if s not in bound and "disk" not in c
                           and cfg[s].get(_LIB_KIND_MARK, "") != "media"]},
        "missing": missing, "differs": getattr(cfg, "v3_differs", []),
        "own_machine": cfg.get("install", "self", fallback="").strip().lower() != "no",
    }


# axis → (the outside program tools/osa-tool.sh finds, what it runs with)
_AXES = (("ours", "", "make new · tools/prun.sh · tools/wbox.sh"), ("qemu", "qemu", "make new-dos · the benches"),
         ("86box", "86box", "tools/86run.sh"), ("bochs", "bochs", "make new-bochs"),
         ("dosbox", "dosbox", "tools/bench-app.sh"), ("dosbox-x", "dosbox-x", "tools/winbench/osab/osab-run.sh"))


def cmd_check(path: str) -> int:
    """What of the ini is here, and so which axes can run it on this computer.  Exit 1 = ours cannot."""
    r = resolve(path)
    print(f"machine   {r['name']} — {r['description']}")
    for m in r["missing"]:
        print(f"missing   ★{m['what']}: {m['path']}\n          {m['get']}")
    for n, a in r["assets"].items():
        if a["kind"] == "media" and not os.path.isdir(a["folder"]) and not any(m["what"] == f"asset {n}" for m in r["missing"]):
            print(f"left out  asset {n} (only for choosing discs while it runs): {assets.how_to_get(n)}")
    if not r["missing"]:
        print("files     all here")
    for axis, tool, how in _AXES:
        why, notes, ar = [], [], r
        if tool:
            try:
                ar = resolve(path, axis)
                notes = ini_axes.runs_on(ar, axis)
            except SystemExit as e:
                why.append(ini_v3.say(str(e)))
            t = subprocess.run(["bash", "tools/osa-tool.sh", tool], capture_output=True, text=True)
            if t.returncode:
                why.append(t.stderr.strip().splitlines()[-1] if t.stderr.strip() else f"no {tool}")
        if ar["missing"]:
            why.insert(0, "the files above" if ar["missing"] == r["missing"] else "no " + " · ".join(m["path"] for m in ar["missing"]))
        print(f"{axis:<9} {'no — ' + ' · '.join(why) if why else f'can run ({how})'}")
        if not why:
            for x in notes:
                print(f"            {x}")
    return 1 if r["missing"] else 0


# ================================================================== #
# Dispatcher                                                           #
# ================================================================== #

def main() -> None:
    # The shell scripts compare these lines as text: a native Windows Python writes CRLF, and the «\r» made
    # run-lib-disks.sh miss the lib-copies match — doskit · winkit went out WITHOUT their :cow overlay (wnew, 11-27).
    sys.stdout.reconfigure(newline="\n")
    if len(sys.argv) < 2:
        print(__doc__, file=sys.stderr)
        sys.exit(2)
    if sys.argv[1] == "--axis" and len(sys.argv) > 3:     # the ini as that axis sees it: its [axis.<name>] laid over
        global _axis
        _axis = sys.argv[2]
        if _axis not in ini_v3.AXES:
            sys.exit(f"config.py: --axis {_axis}: one of {', '.join(ini_v3.AXES)}")
        del sys.argv[1:3]
    cmd = sys.argv[1]
    if cmd == "get" and len(sys.argv) == 4:
        cmd_get(sys.argv[2], sys.argv[3])
    elif cmd == "devices" and len(sys.argv) == 3:
        cmd_devices(sys.argv[2])
    elif cmd == "dump-make" and len(sys.argv) == 3:
        cmd_dump_make(sys.argv[2])
    elif cmd == "dump-header" and len(sys.argv) == 3:
        cmd_dump_header(sys.argv[2])
    elif cmd == "qemu-devices" and len(sys.argv) == 5 and sys.argv[3] == "--side":
        cmd_qemu_devices(sys.argv[2], sys.argv[4])
    elif cmd == "folder-volumes" and len(sys.argv) == 3:
        cmd_folder_volumes(sys.argv[2])
    elif cmd in ("kvm-host-disks", "build-deps") and len(sys.argv) == 4 and sys.argv[3] == "--folders":
        (cmd_kvm_host_disks if cmd == "kvm-host-disks" else cmd_build_deps)(sys.argv[2], True)
    elif cmd == "kvm-host-disks" and len(sys.argv) == 3:
        cmd_kvm_host_disks(sys.argv[2])
    elif cmd == "bochs-devices" and len(sys.argv) == 3:
        cmd_bochs_devices(sys.argv[2])
    elif cmd == "86box-devices" and len(sys.argv) == 3:
        cmd_86box_devices(sys.argv[2])
    elif cmd == "topology-ini" and len(sys.argv) == 3:
        cmd_topology_ini(sys.argv[2])
    elif cmd == "guest-images" and len(sys.argv) == 3:
        cmd_guest_images(sys.argv[2])
    elif cmd == "img-prep" and len(sys.argv) == 3:
        cmd_img_prep(sys.argv[2])
    elif cmd == "c-image-name" and len(sys.argv) == 3:
        cmd_c_image_name(sys.argv[2])
    elif cmd == "c-image-source" and len(sys.argv) == 3:
        cmd_c_image_source(sys.argv[2])
    elif cmd == "lib-copies" and len(sys.argv) == 3:
        cmd_lib_copies(sys.argv[2])
    elif cmd == "lib-copies" and len(sys.argv) == 4 and sys.argv[3] == "--raw":
        cmd_lib_copies(sys.argv[2], True)
    elif cmd == "lib-states" and len(sys.argv) == 3:
        cmd_lib_states(sys.argv[2])
    elif cmd == "build-deps" and len(sys.argv) == 3:
        cmd_build_deps(sys.argv[2])
    elif cmd == "instance-target" and len(sys.argv) == 3:
        cmd_instance_target(sys.argv[2])
    elif cmd == "resolve" and len(sys.argv) == 3:
        print(json.dumps(resolve(sys.argv[2]), ensure_ascii=False, indent=2))
    elif cmd == "qemu-machine" and len(sys.argv) in (3, 4):
        cmd_qemu_machine(sys.argv[2], sys.argv[3] if len(sys.argv) == 4 else "pa")
    elif cmd == "dosbox-machine" and len(sys.argv) == 4 and sys.argv[2] in ("dosbox", "dosbox-x"):
        cmd_dosbox_machine(sys.argv[3], sys.argv[2])
    elif cmd == "86box-card" and len(sys.argv) == 3:
        print(ini_axes.box86_card(resolve(sys.argv[2], "86box")))
    elif cmd == "runs-on" and len(sys.argv) == 4 and sys.argv[2] in (*ini_v3.AXES, "box"):
        cmd_runs_on(sys.argv[2], sys.argv[3])
    elif cmd == "machine" and len(sys.argv) == 4:
        cmd_machine(sys.argv[2], sys.argv[3])
    elif cmd == "check" and len(sys.argv) == 3:
        sys.exit(cmd_check(sys.argv[2]))
    elif cmd == "setup-ini" and len(sys.argv) == 3:
        cmd_setup_ini(sys.argv[2])
    else:
        print(__doc__, file=sys.stderr)
        sys.exit(2)


if __name__ == "__main__":
    try:
        main()
    except SystemExit as e:
        raise SystemExit(ini_v3.say(e.code) if isinstance(e.code, str) else e.code)
