#!/usr/bin/env python3
"""tools/ini-v3-selftest.py — the v3 reader (tools/ini_v3.py): what a mistaken ini is told, and what a right one becomes."""
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HEAD = "[experiment]\nschema = v3\nname = t\ndescription = t\n"
M = "[disk.c]\nsize_mb = 64\n[machine]\nram_mb = 64\nprimary_master = hdd c\n"
ASSET_C = "[disk.c]\nimage = winkit:\nstate = a.osad\n[machine]\nram_mb = 64\nprimary_master = hdd c\n"
MANAGER = "[install]\nboot = manager\n"

# (command, the ini after HEAD, a part of the answer; "-" in front = and it must fail)
CASES = [
    ("setup-ini", "", "-no [machine] section"),
    ("setup-ini", MANAGER + "[disk.c]\nsize_mb = 5\n", "-[disk.c] without a [machine]"),
    ("setup-ini", M + "primary_slave = hdd d\n", "-`d` is not a [disk.*]"),
    ("setup-ini", M + "primary_slave = hdd c\n", "-in another slot already"),
    ("setup-ini", M + "primary_slave = hdd media:\n", "-not a disk for a guest"),
    ("setup-ini", M + "secondary_master = cd media:\n", "-which file of it?"),
    ("setup-ini", M + "secondary_master = cd nope:/a.iso\n", "-no asset «nope»"),
    ("setup-ini", M + "secondary_master_media = media:/a.iso\n", "-v3 writes it after the kind"),
    ("setup-ini", M + "primary_slave = hdd host:x\n", "-no [host.<bus>.x]"),
    ("setup-ini", M + "vidoe = s3\n", "-unknown key `vidoe` in instance [machine]"),
    ("setup-ini", M + "[NVME.boot]\nbuild = synthesize\n", "-is not a v3 section"),
    ("setup-ini", M + "[disk.d]\nsize_mb = 5\n", "-[disk.d] is in no slot"),
    ("setup-ini", M + "[install]\nself = no\n", "-no [machine] section means it"),
    ("setup-ini", M + "[axis.vmware]\nvideo = std\n", "-one of axis.qemu"),
    ("setup-ini", M + "[axis.qemu]\nprimary_slave = hdd zz\n", "-`zz` is not a [disk.*]"),
    ("86box-card", M + "video = std\n", "-say what to use there: [axis.86box] video"),
    ("86box-card", M + "video = std\n[axis.86box]\nvideo = s3_trio64\n", "s3_trio64_pci"),
    ("runs-on qemu", M + "video = s3_trio64\n", "-QEMU has no `video = s3_trio64`"),
    ("runs-on qemu", M + "video = s3_trio64\n[axis.qemu]\nvideo = std\n", "video = std   (ini: s3_trio64)"),
    ("runs-on qemu", M + "video = s3_trio64\nvideo_bios = real\n[axis.qemu]\nvideo = std\n", "video = std"),   # its option goes too
    ("runs-on qemu", M + "video = std\nsystem_bios = real\n", "-no Award BIOS"),
    ("runs-on qemu", M + "video = std\nprimary_slave = hdd winkit:\nsecondary_master = cd meta:/A.ISO\n", "-inside something of ours"),
    ("runs-on box", M + "[host.usb.x]\nimage = a.img\n", "-this computer's real ones"),
    ("runs-on box", M, ""),
    ("qemu-machine", M + "video = std\nnic1 = none\n", "ide-hd,drive=c,bus=ide.0,unit=0,bootindex=0"),
    ("--axis qemu c-image-source", M.replace("size_mb = 64", "image = a.img") + "[axis.qemu]\ndisk.c = b.img\n", "b.img"),
    ("--axis qemu machine", M + "[axis.qemu]\ncpu_model = coreduo\n", "coreduo"),
    ("dosbox-machine dosbox-x", M + "video = s3_trio64\nnic1 = none\n", "machine = svga_s3trio64"),
    ("86box-devices", M + "[host.usb.x]\nimage = a.img\n", "-only our app can"),
    ("kvm-host-disks", M + "[host.usb.x]\nimage = a.img\n", "a.img:usb"),
    ("guest-images", M, "C.IMG"),
    ("topology-ini", M + "secondary_master = cd meta:/BOOT.ISO\n", "BOOT.ISO"),
    ("lib-states", ASSET_C, "a.osad"),
    ("get host.ram_mb", M, "512"),
    ("get host.ram_mb", M + "[host]\nram_mb = 700\n", "700"),
    ("get NVME.boot.main.cpu", M, "host"),
    ("get install.self", MANAGER, "no"),
]


def main() -> int:
    bad = 0
    with tempfile.TemporaryDirectory() as d:
        ini = Path(d) / "t.ini"
        for cmd, body, want in CASES:
            ini.write_text(HEAD + body)
            c, *rest = cmd.split()
            args = {"get": [c, str(ini), *rest], "--axis": [c, *rest, str(ini), *(["cpu_model"] if rest[-1:] == ["machine"] else [])]}.get(
                c, [c, *rest, str(ini)])
            r = subprocess.run([sys.executable, "tools/config.py", *args], cwd=ROOT,
                               capture_output=True, text=True)
            fails, want = want.startswith("-"), want.lstrip("-")
            out = r.stdout + r.stderr
            if want not in out or fails != (r.returncode != 0) or "Traceback" in out:
                bad += 1
                print(f"FAIL {cmd}: expected «{want}» (exit {'≠' if fails else '='} 0), got {r.returncode}:\n"
                      f"{body}→ {out.strip()[:400]}\n")
    print(f"ini-v3-selftest: {len(CASES) - bad}/{len(CASES)}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
