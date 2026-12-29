#!/usr/bin/env python3
"""
qctl.py — stateless control CLI for OS Adapter QEMU sessions

Each invocation opens a fresh QMP connection to a session started by
tools/qrun.sh, runs one command, prints the result, and exits.  Session
state lives entirely in the running QEMU process; this script holds none.

That makes qctl friendly for an agent that drives debugging via one-shot
shell commands — there is no interactive monitor, no persistent process,
no terminal needed.

Usage:
    tools/qctl.py [--name NAME] <command> [args...]

Common commands:
    status                       show session info and run state
    pause                        stop the VM
    cont                         resume the VM
    save TAG                     RAM/device snapshot to vmstate node
    load TAG                     restore RAM/device snapshot
    snaps                        list snapshots in vmstate
    delsnap TAG                  delete a snapshot
    pmem ADDR LEN OUT            dump L1 physical memory to host file
    regs [--all]                 CPU registers (L2 when inside VMRUN)
    gregs                        L2 guest registers (VMCB + vcpu->gprs)
    gmem ADDR LEN [OUT]          read L2 guest physical memory
    break                        force checkpoint entry (next VMEXIT)
    chk-cmd resume               resume from checkpoint pause
    chk-cmd bp GPA TYPE NAME    set breakpoint while paused at checkpoint
    chk-cmd dump GPA LEN        dump guest memory while paused
    chk-cmd regs                dump guest registers while paused
    chk-cmd poke GPA HEXBYTES   write guest memory while paused
    chk-cmd setreg REG VALUE    set guest register while paused
    chk-cmd trace                dump last 32 VMMCALL trace entries
    chk-cmd trace-stream on|off  toggle live trace streaming (non-stopping)
    chk-cmd trace-clear          clear trace ring (non-stopping)
    chk-cmd snap-debug           save out-of-band snapshot to SNAPDBG.BIN
    snap-export OUTFILE [--slot N] [--image PATH]
                                  extract SNAPDBG.BIN or slot N from a live
                                  session or a static image → host file
    screenshot [FILE]             capture guest screen as PNG
    info ARGS...                 any HMP "info" command
    hmp 'CMD'                    raw HMP command
    qmp '{"execute":"..."}'      raw QMP command
    wait MARKER [--timeout SEC]  block until "[CHK] MARKER" appears in host.log
    wait-checkpoint MARKER [--save] [--save-as TAG]
                                 wait, then pause (and optionally snapshot)
    quit                         quit QEMU

gregs/gmem require [DBGINFO] ImageBase=0x... in host.log (emitted by
OS Adapter at boot). The ImageBase is cached in session.json automatically.
Symbol offsets are read from build/BOOTX64.so via nm.

For raw memory inspection:
    tools/qctl.py pmem 0x7c00 0x200 /tmp/mbr.bin    # L1 physical
    tools/qctl.py gmem 0x7c00 0x200 /tmp/mbr.bin    # L2 guest physical
    tools/qctl.py gmem 0x046C 4                      # BDA tick counter (hex dump)
"""

from __future__ import annotations

import argparse
import json
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Optional


PROJECT_ROOT = Path(__file__).resolve().parents[1]
SESSION_ROOT = PROJECT_ROOT / "build" / "qsession"
ELF_PATH = PROJECT_ROOT / "build" / "BOOTX64.so"


# ---------------------------------------------------------------- session

def session_meta(name: str) -> dict:
    meta_path = SESSION_ROOT / name / "session.json"
    if not meta_path.exists():
        sys.exit(
            f"qctl: no session '{name}' (expected {meta_path}).\n"
            f"      Start one with: tools/qrun.sh --name {name}"
        )
    return json.loads(meta_path.read_text())


def _save_meta(meta: dict) -> None:
    meta_path = Path(meta["session_dir"]) / "session.json"
    meta_path.write_text(json.dumps(meta, indent=2) + "\n")


# ---------------------------------------------------------------- L1/L2 introspection

def _get_image_base(meta: dict) -> Optional[int]:
    """Get EFI ImageBase, cached in session.json."""
    cached = meta.get("image_base")
    if cached is not None:
        return int(cached, 16) if isinstance(cached, str) else cached
    # Parse from host.log
    log_path = Path(meta["host_log"])
    if log_path.exists():
        for line in log_path.open(errors="replace"):
            m = re.search(r'\[DBGINFO\] ImageBase=(?:0x)?([0-9a-fA-F]+)', line)
            if m:
                val = int(m.group(1), 16)
                meta["image_base"] = f"0x{val:X}"
                _save_meta(meta)
                return val
    return None


def _get_sym_offsets() -> dict[str, int]:
    """Read symbol offsets from the ELF via nm. Cached per process."""
    if hasattr(_get_sym_offsets, "_cache"):
        return _get_sym_offsets._cache
    result = {}
    if not ELF_PATH.exists():
        return result
    try:
        out = subprocess.check_output(
            ["nm", str(ELF_PATH)], text=True, stderr=subprocess.DEVNULL
        )
    except (subprocess.CalledProcessError, FileNotFoundError):
        return result
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            result[parts[2]] = int(parts[0], 16)
    _get_sym_offsets._cache = result
    return result


def _phys_addr(meta: dict, sym_name: str) -> Optional[int]:
    """Resolve a symbol to its L1 physical address (identity-mapped)."""
    base = _get_image_base(meta)
    if base is None:
        return None
    syms = _get_sym_offsets()
    off = syms.get(sym_name)
    if off is None:
        return None
    return base + off


def _pmem_read(q: QMP, addr: int, length: int) -> bytes:
    """Read L1 physical memory via QMP pmemsave and return bytes."""
    with tempfile.NamedTemporaryFile(delete=False, suffix=".bin") as f:
        tmp = f.name
    try:
        q.hmp(f'pmemsave {addr} {length} "{tmp}"')
        return Path(tmp).read_bytes()
    finally:
        try:
            os.unlink(tmp)
        except OSError:
            pass


def _read_u64(q: QMP, addr: int) -> int:
    return struct.unpack("<Q", _pmem_read(q, addr, 8))[0]


def _read_u32(q: QMP, addr: int) -> int:
    return struct.unpack("<I", _pmem_read(q, addr, 4))[0]


def _read_u16(q: QMP, addr: int) -> int:
    return struct.unpack("<H", _pmem_read(q, addr, 2))[0]


# VMCB state save area offsets (AMD SVM)
_VMCB = {
    "ES":     0x400, "CS":     0x410, "SS":     0x420, "DS":     0x430,
    "FS":     0x440, "GS":     0x450, "GDTR":   0x460, "LDTR":   0x470,
    "IDTR":   0x480, "TR":     0x490,
    "EFER":   0x4D0, "CR4":    0x548, "CR0":    0x558,
    "RFLAGS": 0x570, "RIP":    0x578, "RSP":    0x5D8, "RAX":    0x5F8,
}

# vmcb_seg_t: selector(u16) + attrib(u16) + limit(u32) + base(u64) = 16 bytes
def _parse_vmcb_seg(data: bytes) -> dict:
    sel, attr, lim = struct.unpack_from("<HHI", data, 0)
    base = struct.unpack_from("<Q", data, 8)[0]
    return {"sel": sel, "attr": attr, "limit": lim, "base": base}


def _parse_hmp_regs(text: str) -> dict:
    """Parse HMP 'info registers' output into a dict."""
    regs = {}

    # Segment registers first (XX =SEL BASE LIMIT ATTR) — must parse before
    # scalar regex eats the segment names.
    for m in re.finditer(
        r'(ES|CS|SS|DS|FS|GS)\s+=([0-9a-fA-F]+)\s+'
        r'([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)',
        text
    ):
        name = m.group(1)
        regs[f"{name}_sel"]   = int(m.group(2), 16)
        regs[f"{name}_base"]  = int(m.group(3), 16)
        regs[f"{name}_limit"] = int(m.group(4), 16)
        regs[f"{name}_attr"]  = int(m.group(5), 16)

    # Scalar registers: NAME=HEXVALUE
    for m in re.finditer(
        r'\b([ER]?[ABCD]X|[ER]?[SD]I|[ER]?BP|[ER]?SP|[ER]?IP|'
        r'R[89]|R1[0-5]|EFL|EFER|CR[0-4])\s*=\s*([0-9a-fA-F]+)',
        text
    ):
        regs[m.group(1)] = int(m.group(2), 16)

    return regs


def _l2_regs_from_cpu(cpu: dict) -> tuple[dict, dict, dict]:
    """Extract L2 registers from parsed HMP output.
    Returns (gprs, scalars, segs) dicts ready for printing."""

    def get(*names: str) -> int:
        for n in names:
            if n in cpu:
                return cpu[n]
        return 0

    gprs = {
        "RAX": get("RAX", "EAX"), "RBX": get("RBX", "EBX"),
        "RCX": get("RCX", "ECX"), "RDX": get("RDX", "EDX"),
        "RSI": get("RSI", "ESI"), "RDI": get("RDI", "EDI"),
        "RBP": get("RBP", "EBP"), "RSP": get("RSP", "ESP"),
        "R8":  get("R8"),  "R9":  get("R9"),
        "R10": get("R10"), "R11": get("R11"),
        "R12": get("R12"), "R13": get("R13"),
        "R14": get("R14"), "R15": get("R15"),
    }
    scalars = {
        "RIP":    get("RIP", "EIP"),
        "RFLAGS": get("EFL"),
        "CR0":    get("CR0"), "CR4": get("CR4"), "EFER": get("EFER"),
    }
    segs = {}
    for s in ["CS", "DS", "ES", "SS", "FS", "GS"]:
        segs[s] = {
            "sel":   cpu.get(f"{s}_sel", 0),
            "base":  cpu.get(f"{s}_base", 0),
            "limit": cpu.get(f"{s}_limit", 0),
            "attr":  cpu.get(f"{s}_attr", 0),
        }
    return gprs, scalars, segs


def _l2_regs_from_vmcb(q: QMP, meta: dict) -> tuple[dict, dict, dict]:
    """Read L2 registers from VMCB + vcpu->gprs via pmem.
    Returns (gprs, scalars, segs) dicts ready for printing."""
    vcpu_addr = _phys_addr(meta, "vcpu")
    if vcpu_addr is None:
        sys.exit("qctl: gregs: cannot resolve 'vcpu' — ImageBase not found")

    vcpu_ptr = _read_u64(q, vcpu_addr)
    if vcpu_ptr == 0:
        sys.exit("qctl: gregs: vcpu pointer is NULL")

    # struct vcpu { ops(8), gprs(112), backend(8) }
    gprs_data = _pmem_read(q, vcpu_ptr + 8, 14 * 8)
    gpr_names = ["RBX","RCX","RDX","RSI","RDI","RBP",
                  "R8","R9","R10","R11","R12","R13","R14","R15"]
    gprs = {}
    for i, name in enumerate(gpr_names):
        gprs[name] = struct.unpack_from("<Q", gprs_data, i * 8)[0]

    vmcb_ptr = _read_u64(q, vcpu_ptr + 120)
    if vmcb_ptr == 0:
        sys.exit("qctl: gregs: VMCB pointer is NULL")

    gprs["RAX"] = _read_u64(q, vmcb_ptr + _VMCB["RAX"])
    gprs["RSP"] = _read_u64(q, vmcb_ptr + _VMCB["RSP"])

    scalars = {
        "RIP":    _read_u64(q, vmcb_ptr + _VMCB["RIP"]),
        "RFLAGS": _read_u64(q, vmcb_ptr + _VMCB["RFLAGS"]),
        "CR0":    _read_u64(q, vmcb_ptr + _VMCB["CR0"]),
        "CR4":    _read_u64(q, vmcb_ptr + _VMCB["CR4"]),
        "EFER":   _read_u64(q, vmcb_ptr + _VMCB["EFER"]),
    }

    segs = {}
    for sname in ["CS","DS","ES","SS","FS","GS"]:
        raw = _pmem_read(q, vmcb_ptr + _VMCB[sname], 16)
        segs[sname] = _parse_vmcb_seg(raw)

    return gprs, scalars, segs


# ---------------------------------------------------------------- QMP

class QMP:
    """Minimal QMP client. One connection per qctl invocation."""

    def __init__(self, sock_path: str, timeout: float = 5.0):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(timeout)
        self.s.connect(sock_path)
        self.f = self.s.makefile("rwb", buffering=0)
        self._recv()  # greeting
        self._send({"execute": "qmp_capabilities"})
        self._recv()

    def _send(self, obj: dict) -> None:
        self.f.write((json.dumps(obj) + "\n").encode())

    def _recv(self) -> dict:
        line = self.f.readline()
        if not line:
            raise RuntimeError("QMP connection closed unexpectedly")
        return json.loads(line.decode())

    def cmd(self, execute: str, arguments: Optional[dict] = None) -> dict:
        msg: dict = {"execute": execute}
        if arguments is not None:
            msg["arguments"] = arguments
        self._send(msg)
        # Skip async events; return the first reply that has return/error.
        while True:
            r = self._recv()
            if "event" in r and "return" not in r and "error" not in r:
                continue
            return r

    def hmp(self, line: str) -> str:
        r = self.cmd("human-monitor-command", {"command-line": line})
        if "error" in r:
            raise RuntimeError(r["error"].get("desc", str(r["error"])))
        return r.get("return", "")

    def close(self) -> None:
        try:
            self.f.close()
        finally:
            try:
                self.s.close()
            except Exception:
                pass


def open_qmp(name: str) -> tuple[QMP, dict]:
    meta = session_meta(name)
    return QMP(meta["qmp_sock"]), meta


def _check(r: dict, what: str) -> None:
    if "error" in r:
        sys.exit(f"qctl: {what}: {r['error'].get('desc', r['error'])}")


def _job_wait(q: QMP, job_id: str, timeout: float = 60.0) -> Optional[str]:
    """Poll query-jobs until job concludes. Returns error string or None."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        r = q.cmd("query-jobs")
        if "error" in r:
            return r["error"].get("desc", str(r["error"]))
        job = next((j for j in r.get("return", []) if j.get("id") == job_id), None)
        if job is None:
            return f"job {job_id} disappeared"
        st = job.get("status")
        if st == "concluded":
            err = job.get("error")
            q.cmd("job-dismiss", {"id": job_id})
            return err
        if st in ("aborting",):
            q.cmd("job-dismiss", {"id": job_id})
            return job.get("error", "aborted")
        time.sleep(0.05)
    return f"timeout waiting for job {job_id}"


def _new_job_id(prefix: str) -> str:
    return f"{prefix}-{int(time.time() * 1000)}"


# ---------------------------------------------------------------- commands

def cmd_status(args: argparse.Namespace) -> None:
    meta = session_meta(args.name)
    pid_file = Path(meta["pid_file"])
    pid_str = pid_file.read_text().strip() if pid_file.exists() else "?"
    alive = False
    try:
        os.kill(int(pid_str), 0)
        alive = True
    except (OSError, ValueError):
        pass
    print(f"name:    {meta['name']}")
    print(f"mode:    {meta['mode']}")
    print(f"pid:     {pid_str} ({'alive' if alive else 'dead'})")
    print(f"qmp:     {meta['qmp_sock']}")
    print(f"gdb:     {meta['gdb_sock']}")
    print(f"hostlog: {meta['host_log']}")
    print(f"testimg: {meta['test_img']}")
    if alive:
        try:
            q = QMP(meta["qmp_sock"])
            r = q.cmd("query-status")
            st = r.get("return", {})
            print(f"vmstate: {st.get('status')} (running={st.get('running')})")
            q.close()
        except Exception as e:
            print(f"vmstate: <qmp error: {e}>")


def cmd_pause(args: argparse.Namespace) -> None:
    q, _ = open_qmp(args.name)
    try:
        _check(q.cmd("stop"), "stop")
        print("paused")
    finally:
        q.close()


def cmd_cont(args: argparse.Namespace) -> None:
    q, _ = open_qmp(args.name)
    try:
        _check(q.cmd("cont"), "cont")
        print("running")
    finally:
        q.close()


def _ensure_navigate(meta: dict, op: str) -> None:
    if meta.get("mode") != "navigate":
        sys.exit(
            f"qctl: '{op}' requires navigate mode "
            f"(session '{meta['name']}' is in {meta['mode']} mode).\n"
            f"      Restart with: tools/qrun.sh --name {meta['name']} --mode navigate"
        )


def cmd_save(args: argparse.Namespace) -> None:
    meta = session_meta(args.name)
    _ensure_navigate(meta, "save")
    q = QMP(meta["qmp_sock"])
    try:
        jid = _new_job_id("save")
        r = q.cmd("snapshot-save", {
            "job-id":   jid,
            "tag":      args.tag,
            "vmstate":  "vmstate",
            "devices":  ["vmstate"],
        })
        _check(r, "snapshot-save")
        err = _job_wait(q, jid)
        if err:
            sys.exit(f"qctl: save failed: {err}")
        print(f"saved: {args.tag}")
    finally:
        q.close()


def cmd_load(args: argparse.Namespace) -> None:
    meta = session_meta(args.name)
    _ensure_navigate(meta, "load")
    q = QMP(meta["qmp_sock"])
    try:
        jid = _new_job_id("load")
        r = q.cmd("snapshot-load", {
            "job-id":   jid,
            "tag":      args.tag,
            "vmstate":  "vmstate",
            "devices":  ["vmstate"],
        })
        _check(r, "snapshot-load")
        err = _job_wait(q, jid)
        if err:
            sys.exit(f"qctl: load failed: {err}")
        print(f"loaded: {args.tag}")
    finally:
        q.close()


def cmd_delsnap(args: argparse.Namespace) -> None:
    meta = session_meta(args.name)
    _ensure_navigate(meta, "delsnap")
    q = QMP(meta["qmp_sock"])
    try:
        jid = _new_job_id("del")
        r = q.cmd("snapshot-delete", {
            "job-id":  jid,
            "tag":     args.tag,
            "devices": ["vmstate"],
        })
        _check(r, "snapshot-delete")
        err = _job_wait(q, jid)
        if err:
            sys.exit(f"qctl: delete failed: {err}")
        print(f"deleted: {args.tag}")
    finally:
        q.close()


def cmd_snaps(args: argparse.Namespace) -> None:
    meta = session_meta(args.name)
    _ensure_navigate(meta, "snaps")
    q = QMP(meta["qmp_sock"])
    try:
        # info snapshots inspects all block devices; for vmstate-only setups
        # this still lists what's stored in the vmstate qcow2.
        out = q.hmp("info snapshots")
        print(out.strip() or "(no snapshots)")
    finally:
        q.close()


def cmd_pmem(args: argparse.Namespace) -> None:
    addr   = int(args.addr,   0)
    length = int(args.length, 0)
    out    = os.path.abspath(args.out)
    q, _ = open_qmp(args.name)
    try:
        # pmemsave path is interpreted by QEMU; absolute path is safest.
        # Use a quoted form to tolerate spaces.
        msg = q.hmp(f'pmemsave {addr} {length} "{out}"')
        if msg:
            print(msg.strip())
        print(f"wrote {length} bytes -> {out}")
    finally:
        q.close()


def cmd_regs(args: argparse.Namespace) -> None:
    q, _ = open_qmp(args.name)
    try:
        line = "info registers" + (" -a" if args.all else "")
        print(q.hmp(line).rstrip())
    finally:
        q.close()


def cmd_info(args: argparse.Namespace) -> None:
    q, _ = open_qmp(args.name)
    try:
        print(q.hmp("info " + " ".join(args.what)).rstrip())
    finally:
        q.close()


def cmd_hmp(args: argparse.Namespace) -> None:
    q, _ = open_qmp(args.name)
    try:
        out = q.hmp(args.command)
        if out:
            print(out.rstrip())
    finally:
        q.close()


def cmd_qmp(args: argparse.Namespace) -> None:
    obj = json.loads(args.json)
    if "execute" not in obj:
        sys.exit("qctl: --qmp JSON must contain an 'execute' key")
    q, _ = open_qmp(args.name)
    try:
        r = q.cmd(obj["execute"], obj.get("arguments"))
        print(json.dumps(r, indent=2))
    finally:
        q.close()


def _wait_marker(host_log: Path, marker: str, timeout: float) -> bool:
    """Block until '[CHK] marker' appears in host_log. True on hit."""
    needle = f"[CHK] {marker}".encode()
    deadline = time.monotonic() + timeout
    pos = 0
    while time.monotonic() < deadline:
        if host_log.exists():
            try:
                with host_log.open("rb") as f:
                    f.seek(pos)
                    chunk = f.read()
            except FileNotFoundError:
                chunk = b""
            if needle in chunk:
                return True
            pos += len(chunk)
        time.sleep(0.05)
    return False


def cmd_wait(args: argparse.Namespace) -> None:
    meta = session_meta(args.name)
    if not _wait_marker(Path(meta["host_log"]), args.marker, args.timeout):
        sys.exit(f"qctl: timeout waiting for marker '{args.marker}'")
    print(f"reached: {args.marker}")


def cmd_wait_checkpoint(args: argparse.Namespace) -> None:
    meta = session_meta(args.name)
    chk_sock = meta.get("chk_sock", "")
    if not chk_sock or not Path(chk_sock).exists():
        sys.exit("qctl: wait-checkpoint requires --bp mode\n"
                 "      Start session with: tools/qrun.sh --bp --name ...")
    if not _wait_marker(Path(meta["host_log"]), args.marker, args.timeout):
        sys.exit(f"qctl: timeout waiting for marker '{args.marker}'")
    # In --bp mode, checkpoint_break() is already blocking L1 on COM2.
    # No QMP stop needed — the vCPU is precisely frozen.
    print(f"paused at: {args.marker}")
    if args.save:
        _ensure_navigate(meta, "wait-checkpoint --save")
        q = QMP(meta["qmp_sock"])
        try:
            tag = args.save_as or f"chk_{args.marker}"
            jid = _new_job_id("wsave")
            r = q.cmd("snapshot-save", {
                "job-id":  jid,
                "tag":     tag,
                "vmstate": "vmstate",
                "devices": ["vmstate"],
            })
            _check(r, "snapshot-save")
            err = _job_wait(q, jid)
            if err:
                sys.exit(f"qctl: save failed: {err}")
            print(f"saved: {tag}")
        finally:
            q.close()


def _print_l2_regs(source: str, gprs: dict, scalars: dict, segs: dict) -> None:
    """Pretty-print L2 register state."""
    g, s = gprs, scalars
    print(f"L2 Guest Registers (source: {source})")
    print()
    print(f"RAX={g['RAX']:016X}  RBX={g['RBX']:016X}  "
          f"RCX={g['RCX']:016X}  RDX={g['RDX']:016X}")
    print(f"RSI={g['RSI']:016X}  RDI={g['RDI']:016X}  "
          f"RBP={g['RBP']:016X}  RSP={g['RSP']:016X}")
    print(f"R8 ={g['R8']:016X}  R9 ={g['R9']:016X}  "
          f"R10={g['R10']:016X}  R11={g['R11']:016X}")
    print(f"R12={g['R12']:016X}  R13={g['R13']:016X}  "
          f"R14={g['R14']:016X}  R15={g['R15']:016X}")
    print(f"RIP={s['RIP']:016X}  RFLAGS={s['RFLAGS']:016X}")
    print(f"CR0={s['CR0']:016X}  CR4={s['CR4']:016X}  EFER={s['EFER']:016X}")
    print()
    for sname in ["CS", "DS", "ES", "SS", "FS", "GS"]:
        seg = segs[sname]
        print(f"{sname} ={seg['sel']:04X}  base={seg['base']:016X}  "
              f"limit={seg['limit']:08X}  attr={seg['attr']:04X}")


def cmd_gregs(args: argparse.Namespace) -> None:
    """Dump L2 guest registers.

    If the CPU was paused while executing L2 (EFER.LMA=0), reads the
    current CPU registers directly — these are the live L2 state.

    If the CPU was paused while executing L1 (EFER.LMA=1), reads from
    VMCB + vcpu->gprs — these are the L2 state as of the last VMEXIT.
    """
    meta = session_meta(args.name)
    q = QMP(meta["qmp_sock"])
    try:
        hmp_text = q.hmp("info registers")
        cpu = _parse_hmp_regs(hmp_text)
        efer = cpu.get("EFER", 0)

        if (efer & 0x400) == 0:
            # LMA=0 → CPU has L2 state (L2 was running when paused)
            gprs, scalars, segs = _l2_regs_from_cpu(cpu)
            _print_l2_regs("CPU (L2 was active)", gprs, scalars, segs)
        else:
            # LMA=1 → CPU has L1 state (L1 was handling VMEXIT)
            gprs, scalars, segs = _l2_regs_from_vmcb(q, meta)
            _print_l2_regs("VMCB + gprs (L1 was active)", gprs, scalars, segs)
    finally:
        q.close()


def _gmem_via_pmem(meta: dict, gpa: int, length: int) -> bytes:
    """Legacy gmem path: walk guest_pages[] via QMP pmemsave.  Unreliable
    in nested KVM (both the page-table read and the payload read go
    through the L0 host phys view, which doesn't know about the L1 EPT
    mapping).  Kept as fallback when no checkpoint is in effect."""
    pages_addr = _phys_addr(meta, "guest_pages")
    if pages_addr is None:
        sys.exit("qctl: gmem: cannot resolve 'guest_pages' — ImageBase not found")
    q = QMP(meta["qmp_sock"])
    try:
        result = bytearray()
        offset = 0
        while offset < length:
            cur_gpa = gpa + offset
            page_idx = cur_gpa >> 12
            page_off = cur_gpa & 0xFFF
            chunk_len = min(length - offset, 0x1000 - page_off)
            hva = _read_u64(q, pages_addr + page_idx * 8)
            if hva == 0:
                result.extend(b'\xFF' * chunk_len)
            else:
                result.extend(_pmem_read(q, hva + page_off, chunk_len))
            offset += chunk_len
        return bytes(result)
    finally:
        q.close()


def _gmem_via_snapshot(meta: dict, gpa: int, length: int) -> bytes:
    """Accurate gmem path: trigger a debug snapshot via the COM2 chk-cmd
    channel, mtools out, parse with snap_inspect.  Byte-identical to
    Memory Viewer's mv_read8.  Requires the guest to be paused at a
    checkpoint (cmd_break placed an `at_checkpoint` marker)."""
    name = meta["name"]
    session_dir = Path(meta["session_dir"])

    # 1) Trigger snap-debug — overwrites /SNAPSHOT/SNAPDBG.BIN on the
    #    metapartition.  _chk_send_and_wait blocks on 'K' ack from L1.
    _chk_send_and_wait(name, b'N')

    # 2) Extract to a session-local temp file (kept across calls so a
    #    subsequent debug snapshot can be diffed if needed).
    snap_path = session_dir / "gmem_snap.bin"
    img = Path(meta["test_img"])
    _extract_snapshot(img, "::/SNAPSHOT/SNAPDBG.BIN", snap_path)

    # 3) Parse + read.  Import snap_inspect lazily — keeps qctl usable
    #    even if snap_inspect.py is removed/broken.
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from snap_inspect import Snapshot, GpaUnmapped
    snap = Snapshot.from_file(snap_path)
    try:
        return snap.read_gpa(gpa, length)
    except GpaUnmapped as e:
        sys.exit(f"qctl: gmem: {e}")


def cmd_gmem(args: argparse.Namespace) -> None:
    """Read L2 guest physical memory.

    Path selection:
      - At checkpoint pause (after `qctl break`): uses snapshot path —
        byte-identical to Memory Viewer.  Each call takes a fresh
        debug snapshot (~250 ms).
      - Otherwise: falls back to the legacy pmem path with a stderr
        warning.  Nested-KVM environments make that path unreliable.

    Output format matches the legacy gmem (hex dump or file)."""
    gpa    = int(args.addr, 0)
    length = int(args.length, 0)
    out    = os.path.abspath(args.out) if args.out else None

    meta = session_meta(args.name)
    at_chk = (Path(meta["session_dir"]) / "at_checkpoint").exists()

    if at_chk:
        data = _gmem_via_snapshot(meta, gpa, length)
    else:
        sys.stderr.write(
            "qctl: gmem: not at checkpoint — using legacy pmem path. "
            "Results may be unreliable in nested KVM.  Run `qctl break` "
            "first for byte-identical Memory Viewer results.\n"
        )
        data = _gmem_via_pmem(meta, gpa, length)

    if out:
        Path(out).write_bytes(data)
        print(f"wrote {length} bytes (GPA 0x{gpa:X}) -> {out}")
    else:
        for i in range(0, len(data), 16):
            hex_part = " ".join(f"{b:02X}" for b in data[i:i+16])
            ascii_part = "".join(
                chr(b) if 0x20 <= b < 0x7F else "." for b in data[i:i+16]
            )
            print(f"{gpa+i:08X}  {hex_part:<48s}  {ascii_part}")


# ── Snapshot export (metapartition → host file) ──────────────────────
#
# Pulls /SNAPSHOT/SNAPDBG.BIN (or any slot file) out of the metapartition
# inside the QEMU-mounted disk image, without going through QEMU.  Uses
# the partition's GPT type GUID to locate it, then `mcopy -i img@@offset`
# to read the FAT contents.
#
# The L0/QEMU memory views (pmem / hmp x / hmp xp) are unreliable in the
# nested-KVM topology because they bypass the L1 EFI's EPT mapping for
# L2.  A snapshot file dumped by chk-cmd snap-debug bypasses that
# entirely: it's the same data ui_memview's mv_read8 would read.

# OS Adapter metadata partition type GUID, on-disk byte order.
# Source: src/tools/metadata.h UDOS_META_TYPE_GUID_BYTES.
_UDOS_META_TYPE_GUID = bytes((
    0xBF, 0x68, 0xBC, 0x1D, 0xB4, 0xE6, 0x58, 0x4F,
    0x9E, 0x3A, 0x2C, 0x7D, 0x5F, 0x1A, 0x8B, 0x0E,
))

def _find_meta_partition(img_path: Path) -> tuple[int, int]:
    """Return (byte_offset, byte_size) of the metapartition in img_path.

    Parses the GPT header at LBA 1 and walks partition entries looking
    for the OS Adapter metadata type GUID.  Raises SystemExit on failure.
    Sector size is hard-coded to 512 — qrun.sh produces 512-byte-sector
    raw images and qemu's metadata-partition detection in src/tools/
    host_disk.c hard-codes the same.
    """
    SECTOR = 512
    with img_path.open("rb") as f:
        f.seek(1 * SECTOR)
        hdr = f.read(SECTOR)
        if hdr[:8] != b"EFI PART":
            sys.exit(f"qctl: snap-export: no GPT header in {img_path}")
        # Header fields we need (little-endian)
        parts_lba   = struct.unpack_from("<Q", hdr, 72)[0]
        num_entries = struct.unpack_from("<I", hdr, 80)[0]
        entry_size  = struct.unpack_from("<I", hdr, 84)[0]
        if entry_size < 128 or num_entries > 256:
            sys.exit(f"qctl: snap-export: GPT looks malformed "
                     f"(num={num_entries} sz={entry_size})")
        f.seek(parts_lba * SECTOR)
        table = f.read(num_entries * entry_size)
    for i in range(num_entries):
        e = table[i * entry_size : (i + 1) * entry_size]
        if e[:16] != _UDOS_META_TYPE_GUID:
            continue
        start_lba = struct.unpack_from("<Q", e, 32)[0]
        end_lba   = struct.unpack_from("<Q", e, 40)[0]
        if start_lba == 0:
            continue
        return start_lba * SECTOR, (end_lba - start_lba + 1) * SECTOR
    sys.exit(f"qctl: snap-export: no OS Adapter metadata partition in {img_path}")


def _extract_snapshot(img_path: Path, src_path: str, out_path: Path) -> int:
    """Run mcopy to pull `src_path` (in metapartition FAT) out of the
    given disk image to `out_path` on the host filesystem.  Returns the
    byte count.  Raises SystemExit on failure (mtools missing, GPT
    parse failure, or mcopy error)."""
    import shutil
    if shutil.which("mcopy") is None:
        sys.exit("qctl: snap-export: mtools not found "
                 "(apt install mtools)")
    if not img_path.exists():
        sys.exit(f"qctl: snap-export: image missing: {img_path}")
    offset, _ = _find_meta_partition(img_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    rc = subprocess.run(
        ["mcopy", "-n", "-o", "-i", f"{img_path}@@{offset}",
         src_path, str(out_path)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    if rc.returncode != 0:
        sys.exit(f"qctl: snap-export: mcopy failed (rc={rc.returncode}): "
                 f"{rc.stderr.decode(errors='replace').strip()}")
    return out_path.stat().st_size


def cmd_snap_export(args: argparse.Namespace) -> None:
    """Copy a snapshot file from the metapartition to a host file.

    Source:
      - default: debug snapshot (/SNAPSHOT/SNAPDBG.BIN)
      - `--slot N`: user-saved slot N (/SNAPSHOT/SNAPnnn.BIN)

    Image:
      - default: the live session's test image (requires --name session)
      - `--image PATH`: extract from a static image, no session needed.
        Lets you analyze user-saved snapshots from a stored install
        image, sidestepping any QEMU run.
    """
    if args.slot is not None:
        src = f"::/SNAPSHOT/SNAP{int(args.slot):03d}.BIN"
    else:
        src = "::/SNAPSHOT/SNAPDBG.BIN"

    if args.image:
        img_path = Path(os.path.abspath(args.image))
    else:
        meta = session_meta(args.name)
        img_path = Path(meta["test_img"])

    out_abs = Path(os.path.abspath(args.out))
    sz = _extract_snapshot(img_path, src, out_abs)
    print(f"exported {src} from {img_path.name} ({sz} bytes) -> {out_abs}")


# ── Interactive checkpoint commands ──────────────────────────────────

def _chk_sock_connect(name: str) -> socket.socket:
    """Open a fresh connection to the COM2 checkpoint socket."""
    meta = session_meta(name)
    chk_sock = meta.get("chk_sock", "")
    if not chk_sock or not Path(chk_sock).exists():
        sys.exit("qctl: chk-cmd requires --bp mode\n"
                 "      Start session with: tools/qrun.sh --bp --name ...")
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(chk_sock)
    return s


def _chk_send_and_wait(name: str, payload: bytes) -> None:
    """Send a command to COM2, wait for 'K' ack, print new serial output."""
    meta = session_meta(name)
    host_log = Path(meta["host_log"])

    # Record current log size to show only new output
    log_pos = host_log.stat().st_size if host_log.exists() else 0

    s = _chk_sock_connect(name)
    s.sendall(payload)

    # Wait for 'K' ack from L1 (with timeout)
    s.settimeout(10.0)
    try:
        ack = s.recv(1)
    except socket.timeout:
        sys.exit("qctl: chk-cmd: timeout waiting for ack from L1")
    finally:
        s.close()

    if ack != b'K':
        sys.exit(f"qctl: chk-cmd: unexpected ack byte: {ack!r}")

    # Print new serial output (the command result)
    time.sleep(0.05)  # small delay for COM1 log flush
    if host_log.exists():
        with host_log.open("rb") as f:
            f.seek(log_pos)
            new_data = f.read()
        if new_data:
            sys.stdout.buffer.write(new_data)
            sys.stdout.buffer.flush()


def _parse_int(s: str) -> int:
    """Parse hex (0x...) or decimal integer."""
    return int(s, 0)


REG_IDS = {
    "ax": 0, "bx": 1, "cx": 2, "dx": 3,
    "si": 4, "di": 5, "bp": 6, "sp": 7,
    "ds": 8, "es": 9, "cs": 10, "ss": 11,
    "ip": 12, "fs": 13, "gs": 14,
}

# Mirror of dbg_class_t in src/tools/debug/debug_printf.h.
# Keep in sync when adding classes there.
DBG_CLASSES = {
    "generic": 0,
    "kbd":     1,
    "vga":     2,
    "disk":    3,
    "pit":     4,
    "pci":     5,
    "usb":     6,
    "bios":    7,
    "vcpu":    8,
    "pic":     9,
    "cmos":    10,
    "dma":     11,
    "i8042":   12,
    "sb16":    13,
    "dac":     14,
    "vr":      15,
}


def cmd_chk_cmd(args: argparse.Namespace) -> None:
    """Send an interactive command to a paused checkpoint."""
    subcmd = args.chk_subcmd

    if subcmd == "bp":
        gpa = _parse_int(args.gpa)
        type_map = {"exec": 1, "write": 2, "rw": 4}
        bp_type = type_map.get(args.type, 2)
        name_bytes = args.bp_name.encode("ascii")[:31]
        payload = (b'W'
                   + gpa.to_bytes(4, 'little')
                   + bytes([bp_type])
                   + bytes([len(name_bytes)])
                   + name_bytes)
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "bp-clear":
        gpa = _parse_int(args.gpa)
        payload = b'c' + gpa.to_bytes(4, 'little')
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "dump":
        gpa = _parse_int(args.gpa)
        length = _parse_int(args.length)
        payload = (b'D'
                   + gpa.to_bytes(4, 'little')
                   + length.to_bytes(2, 'little'))
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "regs":
        _chk_send_and_wait(args.name, b'R')

    elif subcmd == "poke":
        gpa = _parse_int(args.gpa)
        data = bytes.fromhex(args.hex_bytes)
        if len(data) > 0x1000:
            sys.exit("qctl: chk-cmd poke: max 4096 bytes")
        payload = (b'M'
                   + gpa.to_bytes(4, 'little')
                   + len(data).to_bytes(2, 'little')
                   + data)
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "setreg":
        reg_name = args.reg.lower()
        if reg_name not in REG_IDS:
            sys.exit(f"qctl: chk-cmd setreg: unknown register '{args.reg}'\n"
                     f"      Valid: {', '.join(REG_IDS.keys())}")
        reg_id = REG_IDS[reg_name]
        value = _parse_int(args.value)
        payload = (b'S'
                   + bytes([reg_id])
                   + value.to_bytes(4, 'little'))
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "hbp":
        src = _parse_int(args.hbp_src)
        local = _parse_int(args.hbp_local)
        payload = b'H' + bytes([src, local])
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "hbp-off":
        src = _parse_int(args.hbp_src)
        local = _parse_int(args.hbp_local)
        payload = b'h' + bytes([src, local])
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "hbp-src":
        src = _parse_int(args.hbp_src)
        payload = b'G' + bytes([src])
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "hbp-src-off":
        src = _parse_int(args.hbp_src)
        payload = b'g' + bytes([src])
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "trace":
        _chk_send_and_wait(args.name, b'T')

    elif subcmd == "trace-stream":
        on = 1 if args.state.lower() in ("on", "1", "true") else 0
        _chk_send_and_wait(args.name, b't' + bytes([on]))

    elif subcmd == "trace-clear":
        _chk_send_and_wait(args.name, b'Z')

    elif subcmd == "log-class":
        cls_arg = args.cls.lower()
        if cls_arg in DBG_CLASSES:
            cls_id = DBG_CLASSES[cls_arg]
        else:
            try:
                cls_id = _parse_int(cls_arg)
            except ValueError:
                sys.exit(f"qctl: chk-cmd log-class: unknown class '{args.cls}'\n"
                         f"      Valid: {', '.join(DBG_CLASSES.keys())} or numeric id")
        if not 0 <= cls_id <= 255:
            sys.exit(f"qctl: chk-cmd log-class: cls id out of range: {cls_id}")
        on = 1 if args.state.lower() in ("on", "1", "true") else 0
        payload = b'L' + bytes([cls_id, on])
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "snap-debug":
        # Dumps an out-of-band snapshot to /SNAPSHOT/SNAPDBG.BIN on the
        # metapartition.  Use `qctl snap-export OUTFILE` next to pull
        # it onto the host filesystem for tools/snap_inspect.py.
        _chk_send_and_wait(args.name, b'N')

    elif subcmd == "hwrt":
        # hw_state save->load->save round-trip self-check — a zero-instruction
        # round trip must be a no-op: the guest hw_state, including the v5
        # guest fxsave (FPU) region, must come back byte-identical.  Result
        # prints to host.log.
        _chk_send_and_wait(args.name, b'Y')

    elif subcmd == "jit":
        # Run one software-JIT window (jit_run): execute implemented
        # instructions until one falls back, advancing the guest.  Count +
        # fallback mnemonic print to host.log.
        _chk_send_and_wait(args.name, b'I')

    elif subcmd == "jit-diff":
        # §5.1 oracle: one jit step vs one native single-step, byte-compared.
        # MATCH/MISMATCH/FALLBACK prints to host.log.  Advances the guest.
        _chk_send_and_wait(args.name, b'J')

    elif subcmd == "jit-sweep":
        # Fast-forward SKIP instructions, then differential-check COUNT
        # (trusted-set skip + sampling).  Summary prints to host.log.
        skip  = _parse_int(args.skip)  & 0xFFFF
        count = _parse_int(args.count) & 0xFFFF
        mode  = getattr(args, "diff_all", "")
        # bit0 = diff every insn; bit1 = full-RAM dirtied-page memory compare (slow).
        # ""/none → trusted-skip+sampling; "all"/"1" → diff-all, fast single-region
        # memory; "full" → diff-all + full-RAM memory (register/CR/seg/FPU are full
        # either way — "full" only widens the MEMORY compare).
        flags = 0
        if mode in ("all", "1", "full"): flags |= 0x01
        if mode == "full":               flags |= 0x02
        payload = (b'K' + skip.to_bytes(2, 'little') + count.to_bytes(2, 'little')
                   + bytes([flags]))
        _chk_send_and_wait(args.name, payload)

    elif subcmd == "jit-sustained":
        # Toggle sustained JIT mode (on/off).  After `chk-cmd resume`
        # the guest runs with jit_run preferred each loop iteration.
        on = 1 if args.state.lower() in ("on", "1", "true") else 0
        _chk_send_and_wait(args.name, b'u' + bytes([on]))

    elif subcmd == "jit-testmode":
        # Toggle pure-JIT TEST mode (on/off).  After `chk-cmd resume` the
        # guest runs ONLY through the JIT, never a VM step; a coverage gap
        # reports "[test-gap]" and halts (no HV switching).  Arm at the COM break.
        on = 1 if args.state.lower() in ("on", "1", "true") else 0
        _chk_send_and_wait(args.name, b'T' + bytes([on]))

    elif subcmd == "jit-markverify":
        # Toggle marker-bounded sweep (on/off).  Pure jit like TEST mode, but the
        # COM's VERIFY_START/END markers trigger a once-per-case full-state jit-vs-
        # HV region comparison ([markverify] MISMATCH on divergence).  Arm at the break.
        on = 1 if args.state.lower() in ("on", "1", "true") else 0
        _chk_send_and_wait(args.name, b'm' + bytes([on]))

    elif subcmd == "testcpu-cfg":
        # Config word a unified TESTCPU .COM reads at its entry break to pick its run
        # mode: bit15 sweep(1)/checksum(0), bits14..0 per-form case count (0=default).
        sweep = 1 if args.mode.lower() in ("sweep", "diff", "1") else 0
        cnt = max(0, min(0x7FFF, int(args.count)))
        cfg = (sweep << 15) | cnt
        _chk_send_and_wait(args.name, b'O' + bytes([cfg & 0xFF, (cfg >> 8) & 0xFF]))

    elif subcmd == "jit-gaplog":
        # Toggle the per-fallback [jit-gap] serial log (default on).  Turn
        # OFF before a fair perf measurement — the per-fallback serial write is
        # by far the dominant jit overhead.  The log is a guarded dev tool
        # (coverage gap-finder), not removed.
        on = 1 if args.state.lower() in ("on", "1", "true") else 0
        _chk_send_and_wait(args.name, b'P' + bytes([on]))

    elif subcmd == "jit-irqverify":
        # Toggle the IRQ-aware differential oracle at the sustained delivery
        # point (jit vectoring vs VM, frozen env, byte-compared).  Mismatches
        # log [irq-diff] to host.log.  Needs sustained mode on.
        on = 1 if args.state.lower() in ("on", "1", "true") else 0
        _chk_send_and_wait(args.name, b'V' + bytes([on]))

    elif subcmd == "jit-eadiag":
        # Arm the mem_ea-failure diagnostic for the next N failures.  Dumps
        # reason + PDE/PTE + CS:RIP + code bytes to host.log ([jit-ea]).
        n = _parse_int(args.count) & 0xFF
        _chk_send_and_wait(args.name, b'E' + bytes([n]))

    elif subcmd == "jit-budget":
        # Bisection: switch to full hypervisor after N JIT-executed guest instructions
        # (0 = disabled).  Set at the pre-run break, then binary-search N.
        n = _parse_int(args.count) & 0xFFFFFFFF
        _chk_send_and_wait(args.name, b'B' + n.to_bytes(4, 'little'))

    elif subcmd == "jit-noirqinj":
        # Causal test: suppress all guest IRQ injection (pending IRQ stays latched).
        on = 1 if args.state.lower() in ("on", "1", "true") else 0
        _chk_send_and_wait(args.name, b'Q' + bytes([on]))

    elif subcmd == "jit-fbmask":
        # Force-fallback instruction classes: bit0=IRET bit1=INTn bit2=far bit3=segload.
        m = _parse_int(args.mask) & 0xFFFFFFFF
        _chk_send_and_wait(args.name, b'F' + m.to_bytes(4, 'little'))

    elif subcmd == "jit-verifymode":
        # Live selective differential: sustained jit + interrupts on,
        # diffing only the verify-list mnemonics (clears the list).
        on = 1 if args.state.lower() in ("on", "1", "true") else 0
        _chk_send_and_wait(args.name, b'z' + bytes([on]))

    elif subcmd == "jit-verify":
        # Add one mnemonic (Zydis mnemonic id) to the live verify list, or "all"
        # to diff EVERY mnemonic (sentinel 0xFFFFFFFF).
        if str(args.mnemonic).lower() == "all":
            mn = 0xFFFFFFFF
        else:
            mn = _parse_int(args.mnemonic) & 0xFFFFFFFF
        _chk_send_and_wait(args.name, b'y' + mn.to_bytes(4, 'little'))

    elif subcmd == "jit-perfstat":
        # JIT throughput: "reset" starts a window, "report" prints
        # ns/insn + insns/sec ([jit-perf]).
        op = 1 if args.op.lower() == "reset" else 0
        _chk_send_and_wait(args.name, b'p' + bytes([op]))

    elif subcmd == "lockstat":
        # Global-lock per-site hold-time stats: "report" dumps the table
        # ([lockstat] cnt avg_us max_us file:line), "reset" clears it.
        op = 1 if args.op.lower() == "reset" else 0
        _chk_send_and_wait(args.name, b'l' + bytes([op]))

    elif subcmd == "i8042-ring":
        # Dump the i8042 in-memory diagnostic event ring ([i8r] lines:
        # port traffic + queue movements) + live state summary.
        _chk_send_and_wait(args.name, b'k')

    elif subcmd == "resume":
        # Clear checkpoint marker before sending resume so other qctl
        # invocations don't race against a stale "at_checkpoint" flag.
        meta = session_meta(args.name)
        marker = Path(meta["session_dir"]) / "at_checkpoint"
        if marker.exists():
            marker.unlink()
        # Also drop any cached snapshot — guest state will advance.
        snap_cache = Path(meta["session_dir"]) / "gmem_snap.bin"
        if snap_cache.exists():
            snap_cache.unlink()
        s = _chk_sock_connect(args.name)
        s.sendall(b"C")
        s.close()
        print("checkpoint resumed")
        return

    else:
        sys.exit(f"qctl: chk-cmd: unknown sub-command '{subcmd}'")


def cmd_break(args: argparse.Namespace) -> None:
    """Force an external checkpoint entry.  Injects Ctrl+Alt+B via QMP
    send-key; input_router catches it (suppressed from guest) and the L1
    enters checkpoint_break() asynchronously — no per-VMEXIT COM2 poll
    needed.  After this, use chk-cmd sub-commands to inspect/modify state."""
    meta = session_meta(args.name)
    host_log = Path(meta["host_log"])
    log_pos = host_log.stat().st_size if host_log.exists() else 0

    # Inject Ctrl+Alt+B as a chord.  Hypervisor's input_router intercepts
    # at rising edge, suppresses from guest, calls checkpoint_break().
    q, _ = open_qmp(args.name)
    try:
        r = q.cmd("send-key", {"keys": [
            {"type": "qcode", "data": "ctrl"},
            {"type": "qcode", "data": "alt"},
            {"type": "qcode", "data": "b"},
        ]})
        if "error" in r:
            sys.exit(f"qctl: break: send-key failed: {r['error'].get('desc')}")
    finally:
        q.close()

    # Wait for 'B' (at Breakpoint) signal on COM2
    s = _chk_sock_connect(args.name)
    s.settimeout(5.0)
    try:
        sig = s.recv(1)
    except socket.timeout:
        sys.exit("qctl: break: timeout — guest did not enter checkpoint.\n"
                 "      Is the VM running? (try 'qctl cont' first)")
    finally:
        s.close()

    if sig != b'B':
        sys.exit(f"qctl: break: unexpected signal byte: {sig!r}")

    # Mark checkpoint state so other commands (gmem) can route via the
    # accurate snapshot path.  Cleared on `chk-cmd resume`.
    (Path(meta["session_dir"]) / "at_checkpoint").touch()

    # Print new serial output (the [BRK] ready line)
    time.sleep(0.05)
    if host_log.exists():
        with host_log.open("rb") as f:
            f.seek(log_pos)
            new_data = f.read()
        if new_data:
            sys.stdout.buffer.write(new_data)
            sys.stdout.buffer.flush()

    print("checkpoint entered — use chk-cmd to inspect, chk-cmd resume to continue")


def cmd_screenshot(args: argparse.Namespace) -> None:
    """Capture the guest screen as a PNG file via QMP screendump."""
    meta = session_meta(args.name)
    if args.out is not None:
        out = str(Path(args.out).resolve())
    else:
        session_dir = meta["session_dir"]
        out = str(Path(session_dir) / f"screenshot_{int(time.time())}.png")
    q = QMP(meta["qmp_sock"])
    try:
        r = q.cmd("screendump", {"filename": out, "format": "png"})
        if "error" in r:
            sys.exit(f"qctl: screenshot failed: {r['error'].get('desc', r['error'])}")
    finally:
        q.close()
    print(out)


def cmd_quit(args: argparse.Namespace) -> None:
    meta = session_meta(args.name)
    try:
        q = QMP(meta["qmp_sock"])
        try:
            q.cmd("quit")
        finally:
            q.close()
    except (FileNotFoundError, ConnectionRefusedError, OSError):
        pass
    print("quit sent")


# ---------------------------------------------------------------- argparse

def _build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="qctl",
        description="stateless control CLI for OS Adapter QEMU sessions",
    )
    p.add_argument("--name", default="default",
                   help="session name (default: %(default)s)")
    sub = p.add_subparsers(dest="cmd", required=True)

    sub.add_parser("status", help="show session info").set_defaults(func=cmd_status)
    sub.add_parser("pause",  help="stop the VM").set_defaults(func=cmd_pause)
    sub.add_parser("cont",   help="resume the VM").set_defaults(func=cmd_cont)

    sp = sub.add_parser("save", help="snapshot RAM/devices to vmstate")
    sp.add_argument("tag")
    sp.set_defaults(func=cmd_save)

    sp = sub.add_parser("load", help="restore RAM/device snapshot")
    sp.add_argument("tag")
    sp.set_defaults(func=cmd_load)

    sub.add_parser("snaps", help="list snapshots").set_defaults(func=cmd_snaps)

    sp = sub.add_parser("delsnap", help="delete a snapshot")
    sp.add_argument("tag")
    sp.set_defaults(func=cmd_delsnap)

    sp = sub.add_parser("pmem", help="dump physical memory to file")
    sp.add_argument("addr",   help="physical address (hex/dec)")
    sp.add_argument("length", help="byte count (hex/dec)")
    sp.add_argument("out",    help="output file path")
    sp.set_defaults(func=cmd_pmem)

    sp = sub.add_parser("regs", help="CPU registers (L2 when in VMRUN)")
    sp.add_argument("--all", "-a", action="store_true", help="all CPUs")
    sp.set_defaults(func=cmd_regs)

    sub.add_parser("gregs", help="L2 guest registers (from VMCB + vcpu->gprs)"
                   ).set_defaults(func=cmd_gregs)

    sp = sub.add_parser("gmem", help="read L2 guest physical memory")
    sp.add_argument("addr",   help="guest physical address (hex/dec)")
    sp.add_argument("length", help="byte count (hex/dec)")
    sp.add_argument("out",    nargs="?", default=None,
                    help="output file (omit for hex dump to stdout)")
    sp.set_defaults(func=cmd_gmem)

    sp = sub.add_parser("info", help="any HMP info command")
    sp.add_argument("what", nargs="+")
    sp.set_defaults(func=cmd_info)

    sp = sub.add_parser("hmp", help="raw HMP command")
    sp.add_argument("command")
    sp.set_defaults(func=cmd_hmp)

    sp = sub.add_parser("qmp", help="raw QMP command (JSON)")
    sp.add_argument("json")
    sp.set_defaults(func=cmd_qmp)

    sp = sub.add_parser("wait", help="block until [CHK] MARKER appears in host log")
    sp.add_argument("marker")
    sp.add_argument("--timeout", type=float, default=30.0)
    sp.set_defaults(func=cmd_wait)

    sp = sub.add_parser("wait-checkpoint",
                        help="wait for marker, pause, optionally snapshot")
    sp.add_argument("marker")
    sp.add_argument("--timeout", type=float, default=30.0)
    sp.add_argument("--save", action="store_true",
                    help="also snapshot RAM/devices after pausing")
    sp.add_argument("--save-as", default=None,
                    help="snapshot tag (default: chk_<marker>)")
    sp.set_defaults(func=cmd_wait_checkpoint)

    # ── break: force external checkpoint entry ──
    sub.add_parser("break",
                   help="force checkpoint entry at next VMEXIT (--bp mode)"
                   ).set_defaults(func=cmd_break)

    # ── chk-cmd: interactive checkpoint commands ──
    sp = sub.add_parser("chk-cmd",
                        help="send command to a paused checkpoint (--bp mode)")
    chk_sub = sp.add_subparsers(dest="chk_subcmd")
    chk_sub.required = True

    bpc_p = chk_sub.add_parser("bp-clear", help="clear breakpoint by GPA (frees DR slot)")
    bpc_p.add_argument("gpa", help="guest physical address (hex/dec)")

    bp_p = chk_sub.add_parser("bp", help="set breakpoint")
    bp_p.add_argument("gpa", help="guest physical address (hex/dec)")
    bp_p.add_argument("type", choices=["exec","write","rw"],
                      help="breakpoint type")
    bp_p.add_argument("bp_name", metavar="name", help="breakpoint label")

    dump_p = chk_sub.add_parser("dump", help="dump guest memory")
    dump_p.add_argument("gpa", help="guest physical address")
    dump_p.add_argument("length", help="byte count")

    chk_sub.add_parser("regs", help="dump guest registers")

    poke_p = chk_sub.add_parser("poke", help="write guest memory")
    poke_p.add_argument("gpa", help="guest physical address")
    poke_p.add_argument("hex_bytes", help="hex data (e.g. 90909090)")

    sreg_p = chk_sub.add_parser("setreg", help="set guest register")
    sreg_p.add_argument("reg", help="register name (ax,bx,...,ds,es,...)")
    sreg_p.add_argument("value", help="16-bit value (hex/dec)")

    hbp_p = chk_sub.add_parser("hbp", help="enable host breakpoint")
    hbp_p.add_argument("hbp_src", help="source module ID (hex/dec)")
    hbp_p.add_argument("hbp_local", help="local ID within module (hex/dec)")

    hbpo_p = chk_sub.add_parser("hbp-off", help="disable host breakpoint")
    hbpo_p.add_argument("hbp_src", help="source module ID (hex/dec)")
    hbpo_p.add_argument("hbp_local", help="local ID within module (hex/dec)")

    hbps_p = chk_sub.add_parser("hbp-src", help="enable all host breakpoints for a source")
    hbps_p.add_argument("hbp_src", help="source module ID (hex/dec)")

    hbpso_p = chk_sub.add_parser("hbp-src-off", help="disable all host breakpoints for a source")
    hbpso_p.add_argument("hbp_src", help="source module ID (hex/dec)")

    chk_sub.add_parser("trace", help="dump last 32 VMMCALL trace entries")

    ts_p = chk_sub.add_parser("trace-stream",
                              help="toggle live VMMCALL trace streaming to serial (non-stopping)")
    ts_p.add_argument("state", choices=["on", "off"], help="stream state")

    chk_sub.add_parser("trace-clear",
                       help="clear the VMMCALL trace ring (non-stopping)")

    lc_p = chk_sub.add_parser("log-class",
                              help="toggle debug_printf class on/off (non-stopping)")
    lc_p.add_argument("cls", help="class name (generic,kbd,vga,...) or numeric id")
    lc_p.add_argument("state", choices=["on", "off"], help="enable or disable")

    chk_sub.add_parser("snap-debug",
                       help="dump out-of-band snapshot to /SNAPSHOT/SNAPDBG.BIN "
                            "(use `snap-export` next to pull it onto the host)")

    chk_sub.add_parser("hwrt",
                       help="hw_state save->load->save round-trip self-check "
                            "(byte-identical incl FPU; result in host.log)")

    chk_sub.add_parser("jit",
                       help="run one software-JIT window (execute until "
                            "fallback; count+mnemonic in host.log)")

    chk_sub.add_parser("jit-diff",
                       help="§5.1 oracle: jit 1 vs native single-step 1, "
                            "byte-compare (MATCH/MISMATCH in host.log)")

    sweep_p = chk_sub.add_parser("jit-sweep",
                       help="fast-forward SKIP insns then differential-check "
                            "COUNT (trusted-skip+sampling; summary in host.log)")
    sweep_p.add_argument("skip",  help="instructions to fast-forward (hex/dec)")
    sweep_p.add_argument("count", help="instructions to differential-check (hex/dec)")
    sweep_p.add_argument("diff_all", nargs="?", default="",
                       help="'all' = diff every insn (fast, single-region memory; "
                            "register/CR/seg/FPU always full); 'full' = also full-RAM "
                            "dirtied-page memory compare (catches multi-region writes, "
                            "but ~100x slower — opt-in)")

    sust_p = chk_sub.add_parser("jit-sustained",
                       help="toggle sustained JIT mode on|off "
                            "(hot loop runs on the JIT after resume)")
    sust_p.add_argument("state", help="on | off")

    test_p = chk_sub.add_parser("jit-testmode",
                       help="toggle pure-JIT TEST mode on|off (no VM step; "
                            "coverage gap reports [test-gap] and halts)")
    test_p.add_argument("state", help="on | off")

    mv_p = chk_sub.add_parser("jit-markverify",
                       help="toggle marker-bounded sweep on|off (per-case full-state "
                            "jit-vs-HV region compare; [markverify] MISMATCH on diff)")
    mv_p.add_argument("state", help="on | off")

    cfg_p = chk_sub.add_parser("testcpu-cfg",
                       help="set a unified TESTCPU .COM's run mode at its entry break: "
                            "checksum|sweep + per-form case count (0=default)")
    cfg_p.add_argument("mode", help="checksum | sweep")
    cfg_p.add_argument("count", nargs="?", default="0", help="per-form case count (0=default)")

    gaplog_p = chk_sub.add_parser("jit-gaplog",
                       help="toggle per-fallback [jit-gap] log on|off "
                            "(turn off for fair perf measurement)")
    gaplog_p.add_argument("state", help="on | off")

    irqv_p = chk_sub.add_parser("jit-irqverify",
                       help="toggle IRQ-aware differential oracle on|off "
                            "(jit vectoring vs VM; needs sustained mode)")
    irqv_p.add_argument("state", help="on | off")

    ead_p = chk_sub.add_parser("jit-eadiag",
                       help="arm mem_ea-failure diagnostic for next N failures "
                            "(dumps reason + PDE/PTE + code bytes)")
    ead_p.add_argument("count", help="number of failures to dump")

    bud_p = chk_sub.add_parser("jit-budget",
                       help="bisection: switch to hypervisor after N JIT-executed guest "
                            "instructions (0=off); set at pre-run break")
    bud_p.add_argument("count", help="guest-instruction budget (hex/dec)")

    noirq_p = chk_sub.add_parser("jit-noirqinj",
                       help="causal test: suppress all guest IRQ injection on|off")
    noirq_p.add_argument("state", help="on | off")

    fbm_p = chk_sub.add_parser("jit-fbmask",
                       help="force-fallback classes: bit0=IRET 1=INTn 2=far 3=segload (hex)")
    fbm_p.add_argument("mask", help="fallback mask (hex/dec)")

    vm_p = chk_sub.add_parser("jit-verifymode",
                       help="live selective differential: sustained+interrupts-on, "
                            "diff only verify-list mnemonics on|off")
    vm_p.add_argument("state", help="on | off")
    vf_p = chk_sub.add_parser("jit-verify",
                       help="add one Zydis mnemonic id to the live verify list, or 'all' to diff every mnemonic")
    vf_p.add_argument("mnemonic", help="Zydis mnemonic id (dec/hex), or 'all'")

    ps_p = chk_sub.add_parser("jit-perfstat",
                       help="JIT throughput: reset a window | report ns/insn + insns/sec")
    ps_p.add_argument("op", choices=["reset", "report"], help="reset (start window) | report")

    ls_p = chk_sub.add_parser("lockstat",
                       help="global-lock hold-time stats per acquire site: report | reset")
    ls_p.add_argument("op", choices=["reset", "report"], help="reset table | report dump")

    chk_sub.add_parser("i8042-ring",
                       help="dump i8042 diagnostic event ring (port traffic + queues) + state summary")

    chk_sub.add_parser("resume", help="resume from checkpoint pause")

    sp.set_defaults(func=cmd_chk_cmd)

    sp = sub.add_parser("screenshot", help="capture guest screen as PNG")
    sp.add_argument("out", nargs="?", default=None,
                    help="output file (default: screenshot_<timestamp>.png)")
    sp.set_defaults(func=cmd_screenshot)

    sp = sub.add_parser("snap-export",
                        help="extract a snapshot file from the metapartition")
    sp.add_argument("out", help="output file on the host")
    sp.add_argument("--slot", default=None,
                    help="user slot number (0..63); omit for SNAPDBG.BIN "
                         "(chk-cmd snap-debug debug snapshot)")
    sp.add_argument("--image", default=None,
                    help="extract from a static image path instead of the "
                         "live session's test.img (lets you analyze user "
                         "snapshots from stored installs without booting)")
    sp.set_defaults(func=cmd_snap_export)

    sub.add_parser("quit", help="quit QEMU").set_defaults(func=cmd_quit)

    return p


def main() -> None:
    args = _build_parser().parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
