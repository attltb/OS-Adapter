#!/usr/bin/env python3
"""
snap_inspect.py — OS Adapter snapshot v2 file inspector + parser library.

The L0/QEMU memory views (`qctl pmem` / HMP `x` / `xp`) are unreliable
in the nested-KVM topology because they bypass the L1 EFI's EPT mapping
for L2.  Snapshot files (debug or user-saved) parsed by this module are
byte-identical to Memory Viewer's view — KVM/QEMU is not in the path.

This tool parses the snapshot v2 file format (see src/tools/snapshot.c
SNAPSHOT_FILE_VERSION = 4).

CLI usage:
    snap_inspect.py info FILE              header + module list + EPT summary
    snap_inspect.py ept  FILE [--gpa GPA]  EPT extent records (filter by GPA)
    snap_inspect.py mem  FILE GPA LEN [OUT]  read guest memory

Library usage (called from qctl gmem etc.):
    from snap_inspect import Snapshot
    s = Snapshot.from_file("/tmp/snap.bin")
    data = s.read_gpa(0x046C, 16)          # bytes, byte-identical to mv_read8

Works on ANY snapshot — debug (SNAPDBG.BIN) or user slots (SNAPnnn.BIN).
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

# ── Constants from src/tools/snapshot.c / src/tools/snapshot.h ──────────
SNAPSHOT_FILE_MAGIC   = 0x32504E53      # 'SNP2' LE
SNAPSHOT_FILE_VERSION = 4
SNAPSHOT_HEADER_SIZE  = 512
SNAPSHOT_HW_SIZE      = 512
TLV_HEADER_SIZE       = 16
EPT_EXTENT_SIZE       = 28
GUEST_PAGE_SIZE       = 4096

# CPU backend ids (src/vm.h VM_BACKEND_*).  All of these emit the SAME
# rebased-VMCB "HWST" hw_state layout (src/vm.h HWST_*), so read_regs decodes
# any of them; the id is informational.  (Historically this map read
# "0=VMX,1=SVM", which predated both the VMX=2/KVM=3 renumbering and the KVM
# pivot — the stale label made KVM snapshots look like an unknown VMX variant.)
BACKEND_NAMES = {1: "SVM", 2: "VMX", 3: "KVM", 4: "86Box"}

# Backends whose hw_state is the rebased-VMCB HWST layout read_regs understands.
HWST_BACKENDS = {1, 3, 4}   # SVM, KVM (both marshal into HWST via *_save_hw_state);
                            # 4 = 86Box (tools/86box/src/src/osa_snap.c cpu_to_hw).

# Known EPT kind tags (snapshot.h EPT_KIND_*)
EPT_KIND_NAMES = {
    0x504D4E55: "UNMP",   # unmapped
    0x4E49414D: "MAIN",   # guest_mem_base
    0x52414756: "VGAR",   # VGA VRAM
    0x4F494253: "SBIO",   # SeaBIOS rom buffer
    0x53424756: "VBIOS",  # VGA option ROM
}

# Known device TLV magics (from src/guest/*/*.c snapshot_register calls).
# Used purely for human-readable labels; unknown magics print as raw hex.
DEVICE_MAGIC_NAMES = {
    int.from_bytes(b"GSF1", "little"): "gus",
    int.from_bytes(b"PIC ", "little"): "pic",
    int.from_bytes(b"PIT ", "little"): "pit",
    int.from_bytes(b"8042", "little"): "i8042",
    int.from_bytes(b"DMA ", "little"): "dma",
    int.from_bytes(b"CMOS", "little"): "cmos",
    int.from_bytes(b"VGA ", "little"): "vga",
    int.from_bytes(b"NE2K", "little"): "ne2k",
    int.from_bytes(b"OPL3", "little"): "opl3",
    int.from_bytes(b"SB16", "little"): "sb16",
    int.from_bytes(b"MPU ", "little"): "mpu401",
    int.from_bytes(b"FDC ", "little"): "fdc",
    int.from_bytes(b"ATA ", "little"): "ata",
    int.from_bytes(b"PIX3", "little"): "piix3",
    int.from_bytes(b"XIDE", "little"): "piix3_ide",
    int.from_bytes(b"PCI ", "little"): "pci",
    int.from_bytes(b"PIRQ", "little"): "pci_irq",
    int.from_bytes(b"ACPI", "little"): "piix4_acpi",
    int.from_bytes(b"44FX", "little"): "i440fx",
    int.from_bytes(b"SMM ", "little"): "smm",
    int.from_bytes(b"IPTR", "little"): "irouter",
}


def magic_str(m: int) -> str:
    """4-byte LE magic → ASCII repr like \"SNP2\".  Non-printable shows as '.'."""
    return "".join(
        chr(b) if 0x20 <= b < 0x7F else "."
        for b in m.to_bytes(4, "little")
    )


def kind_str(tag: int) -> str:
    """EPT kind tag → label.  PRD0..PRDF synthesized; unknowns fall back to ASCII."""
    if tag in EPT_KIND_NAMES:
        return EPT_KIND_NAMES[tag]
    # PRD0..PRDF: 'P'|'R'<<8|'D'<<16|digit<<24
    if (tag & 0xFFFFFF) == int.from_bytes(b"PRD", "little"):
        d = (tag >> 24) & 0xFF
        if 0x30 <= d <= 0x39 or 0x41 <= d <= 0x46:
            return f"PRD{chr(d)}"
    return magic_str(tag)


# ── Header layout (snapshot_header_v2_t, packed, 512 B total) ───────────
# Field offsets are read directly from snapshot.c struct definition.
def parse_header(buf: bytes) -> dict:
    if len(buf) < SNAPSHOT_HEADER_SIZE:
        sys.exit(f"snap-inspect: file too small ({len(buf)} B) for v2 header")
    h = {}
    h["magic"]      = struct.unpack_from("<I", buf, 0)[0]
    h["version"]    = struct.unpack_from("<I", buf, 4)[0]
    h["slot_id"]    = buf[8]
    h["valid"]      = buf[9]
    h["backend_id"] = buf[10]
    h["timestamp_tsc"]     = struct.unpack_from("<Q", buf, 12)[0]
    h["save_wall_seconds"] = struct.unpack_from("<Q", buf, 20)[0]
    h["guest_ram_mb"]      = struct.unpack_from("<I", buf, 28)[0]
    h["vga_vram_mb"]       = struct.unpack_from("<I", buf, 32)[0]
    h["hw_state_offset"]   = struct.unpack_from("<Q", buf, 36)[0]
    h["hw_state_size"]     = struct.unpack_from("<Q", buf, 44)[0]
    h["memory_offset"]     = struct.unpack_from("<Q", buf, 52)[0]
    h["memory_size"]       = struct.unpack_from("<Q", buf, 60)[0]
    h["device_section_offset"] = struct.unpack_from("<Q", buf, 68)[0]
    h["file_size"]         = struct.unpack_from("<Q", buf, 76)[0]
    h["ept_shadow_offset"] = struct.unpack_from("<Q", buf, 84)[0]
    h["ept_shadow_size"]   = struct.unpack_from("<Q", buf, 92)[0]
    # GPRs at 100..212 (14 × u64) — RAX and RSP live in VMCB, not here.
    for i, name in enumerate(["rbx", "rcx", "rdx", "rsi", "rdi", "rbp",
                              "r8", "r9", "r10", "r11", "r12", "r13",
                              "r14", "r15"]):
        h[name] = struct.unpack_from("<Q", buf, 100 + i * 8)[0]
    # Pending event / virtual IRQ at 212..228 — backend-neutral encoding.
    h["pending_event_valid"]      = buf[212]
    h["pending_event_vector"]     = buf[213]
    h["pending_event_kind"]       = buf[214]
    h["pending_event_ec_valid"]   = buf[215]
    h["pending_event_error_code"] = struct.unpack_from("<I", buf, 216)[0]
    h["pending_vintr"]            = buf[220]
    h["pending_vintr_vector"]     = buf[221]
    h["pci_inventory_hash"] = struct.unpack_from("<I", buf, 228)[0]
    h["disk_topology_hash"] = struct.unpack_from("<I", buf, 232)[0]
    h["cpu_feature_hash"]   = struct.unpack_from("<I", buf, 236)[0]
    # label[40] at 244
    label_raw = buf[244:284]
    h["label"] = label_raw.rstrip(b"\x00").decode("ascii", errors="replace")
    h["mode_w"]      = struct.unpack_from("<I", buf, 284)[0]
    h["mode_h"]      = struct.unpack_from("<I", buf, 288)[0]
    # +292 was build_hash; removed 2026-08-01 (never a compat gate, only misled
    # readers into thinking a rebuilt .efi invalidates a snapshot).  Slot kept
    # reserved so every offset after it stays put and old files still parse.
    h["reserved_build_hash"] = struct.unpack_from("<I", buf, 292)[0]
    h["thumb_offset"] = struct.unpack_from("<Q", buf, 296)[0]
    h["thumb_size"]  = struct.unpack_from("<I", buf, 304)[0]
    h["thumb_w"]     = struct.unpack_from("<I", buf, 308)[0]
    h["thumb_h"]     = struct.unpack_from("<I", buf, 312)[0]
    h["saved_time_str"] = buf[316:340].rstrip(b"\x00").decode("ascii", errors="replace")
    h["save_anchor_addr"] = struct.unpack_from("<Q", buf, 340)[0]
    h["mode_kind"]   = buf[348]
    h["mode_bpp"]    = buf[349]
    # Guest-visible CPU descriptor (M4).  +350 int_shadow, +351 reserved_cpu[3],
    # +354 dr[4], so the descriptor starts at 386.  0 = not stated (old file, or
    # an axis that has not filled it) — safe sentinel because no CPU reports an
    # empty vendor / family 0 / a 0 kHz time base.
    h["cpu_vendor"]       = buf[386:398]
    h["cpu_signature"]    = struct.unpack_from("<I", buf, 398)[0]
    h["cpu_features_edx"] = struct.unpack_from("<I", buf, 402)[0]
    h["cpu_features_ecx"] = struct.unpack_from("<I", buf, 406)[0]
    h["cpu_tsc_khz"]      = struct.unpack_from("<I", buf, 410)[0]
    return h


def validate_header(h: dict) -> None:
    if h["magic"] != SNAPSHOT_FILE_MAGIC:
        sys.exit(f"snap-inspect: bad magic 0x{h['magic']:08X} "
                 f"(expected 0x{SNAPSHOT_FILE_MAGIC:08X} 'SNP2')")
    if h["version"] not in (4, 5):
        sys.exit(f"snap-inspect: unsupported version {h['version']} "
                 f"(this tool understands v4/v5)")


# ── Device TLV stream walk ─────────────────────────────────────────────
def walk_device_tlv(buf: bytes, start_offset: int) -> list[dict]:
    """Walk the TLV stream from start_offset, return list of {magic, version,
    fingerprint, payload_size, payload_offset}.  Terminates at the 16-B
    zero sentinel (snapshot.c writes one immediately after the device
    loop)."""
    out = []
    off = start_offset
    while off + TLV_HEADER_SIZE <= len(buf):
        magic, version, fp, size = struct.unpack_from("<IIII", buf, off)
        if magic == 0 and version == 0 and fp == 0 and size == 0:
            break
        out.append({
            "magic": magic, "version": version, "fingerprint": fp,
            "payload_size": size, "payload_offset": off + TLV_HEADER_SIZE,
            "tlv_offset": off,
        })
        off += TLV_HEADER_SIZE + size
        # Defensive: bail if the size pushes us past EOF (corrupt file)
        if off > len(buf):
            break
    return out


# ── EPT extent records ────────────────────────────────────────────────
def read_ept_extents(buf: bytes, h: dict) -> list[dict]:
    """Read the EPT shadow section.  v4 layout = UINT64 record_count then
    record_count × ept_extent_t (28 B packed)."""
    off = h["ept_shadow_offset"]
    sz  = h["ept_shadow_size"]
    if off == 0 or sz == 0:
        return []
    if off + 8 > len(buf):
        sys.exit("snap-inspect: ept_shadow_offset past EOF")
    n = struct.unpack_from("<Q", buf, off)[0]
    rec_start = off + 8
    if rec_start + n * EPT_EXTENT_SIZE > off + sz:
        sys.exit(f"snap-inspect: EPT extent count {n} exceeds shadow "
                 f"section size {sz}")
    extents = []
    for i in range(n):
        e_off = rec_start + i * EPT_EXTENT_SIZE
        page_count, kind_tag, gpa_start, base_offset = struct.unpack_from(
            "<IIQQ", buf, e_off
        )
        perm = buf[e_off + 24]
        extents.append({
            "page_count": page_count,
            "kind_tag":   kind_tag,
            "gpa_start":  gpa_start,
            "base_offset": base_offset,
            "perm":       perm,
            "gpa_end":    gpa_start + page_count * GUEST_PAGE_SIZE,
        })
    return extents


def perm_str(p: int) -> str:
    # GUEST_PERM_R=1, W=2, X=4 — matches src/vm.h
    return ("R" if p & 1 else "-") + ("W" if p & 2 else "-") + ("X" if p & 4 else "-")


# ── Library API: Snapshot class ──────────────────────────────────────
#
# Other tools (e.g. tools/qctl.py's `gmem`) import this class to read
# guest memory accurately in nested-KVM environments, without going
# through the broken pmem path.

class GpaUnmapped(Exception):
    """Raised when a GPA falls outside any EPT extent."""


# Layout file (build/snap_layout.json) holds struct offsets that aren't
# encoded in the snapshot itself — most importantly VGA_SNAP_HEAD_BYTES.
# Built natively from tools/gen_snap_layout.c against the same headers
# the EFI build uses (see Makefile rule).  We resolve it lazily by
# walking up from this script's location.
_LAYOUT_CACHE: dict | None = None

def _load_layout() -> dict:
    global _LAYOUT_CACHE
    if _LAYOUT_CACHE is not None:
        return _LAYOUT_CACHE
    here = Path(__file__).resolve().parent
    for d in (here.parent, here, *here.parents):
        candidate = d / "build" / "snap_layout.json"
        if candidate.exists():
            import json
            _LAYOUT_CACHE = json.loads(candidate.read_text())
            return _LAYOUT_CACHE
    sys.exit("snap_inspect: build/snap_layout.json not found — "
             "run `make build/snap_layout.json` first")


VGA_MAGIC = int.from_bytes(b"VGA ", "little")


class Snapshot:
    """Parsed snapshot v2 file.

    Header + EPT extents are parsed eagerly (cheap).  The MAIN buffer
    RLE index is built on first `read_gpa`/`read_ram` call.  Device
    TLVs (VGA, i440fx, ...) are walked on first reference."""

    def __init__(self, buf: bytes):
        self.buf    = buf
        self.header = parse_header(buf)
        validate_header(self.header)
        self.extents = read_ept_extents(buf, self.header)
        self._main_runs: list | None = None
        self._tlvs:      list | None = None
        self._vram_runs: list | None = None

    @classmethod
    def from_file(cls, path: str | Path) -> "Snapshot":
        return cls(Path(path).read_bytes())

    def tlvs(self) -> list:
        if self._tlvs is None:
            self._tlvs = walk_device_tlv(self.buf, self.header["device_section_offset"])
        return self._tlvs

    def find_tlv(self, magic: int) -> dict | None:
        for t in self.tlvs():
            if t["magic"] == magic:
                return t
        return None

    def hw_state(self) -> bytes:
        """The hw_state section, in the backend-neutral HWST layout (src/vm.h
        HWST_*): the AMD VMCB save area rebased to offset 0, followed by the
        512-byte guest fxsave image.  Every backend marshals into this one
        layout — svm.c raw-copies its VMCB save area; kvm.c (the pivot backend)
        marshals kvm_sregs/kvm_regs into it (src/kvm.c kvm_save_hw_state)."""
        off = self.header["hw_state_offset"]
        sz  = self.header["hw_state_size"]
        return bytes(self.buf[off : off + sz])

    def read_regs(self) -> dict:
        """Decode CPU register state.  Returns a dict with:
          - GPRs:    rax/rbx/rcx/rdx/rsi/rdi/rbp/rsp/r8..r15
          - control: rip, rflags, cr0/cr2/cr3/cr4, efer, dr6, dr7, cpl
          - segs:    cs/ds/es/ss/fs/gs/gdtr/ldtr/idtr/tr — each
                     {'sel', 'attr', 'limit', 'base'}
          - pending: pending_event_*, pending_vintr_* (from header)
        Decoded from the rebased-VMCB HWST layout (src/vm.h HWST_*), which every
        HWST-format backend emits — SVM and KVM alike (HWST_BACKENDS).  The six
        software GPRs + R8..R15 come from the header (snapshot.c fills them via
        the backend's gpr accessors); RAX/RSP and the rest from hw_state."""
        hw = self.hw_state()
        h  = self.header
        if h["backend_id"] not in HWST_BACKENDS:
            name = BACKEND_NAMES.get(h["backend_id"], "unknown")
            raise NotImplementedError(
                f"snap_inspect: regs: no HWST decoder for backend_id="
                f"{h['backend_id']} ({name}); known HWST backends: "
                + ", ".join(f"{i}={BACKEND_NAMES[i]}" for i in sorted(HWST_BACKENDS))
            )

        # Segment descriptor: u16 sel, u16 attrib, u32 limit, u64 base.
        def seg(off):
            sel, attr, lim, base = struct.unpack_from("<HHIQ", hw, off)
            return {"sel": sel, "attr": attr, "limit": lim, "base": base}

        regs = {
            # GPRs — RAX/RSP from VMCB, others from header.
            "rax": struct.unpack_from("<Q", hw, 0x1F8)[0],
            "rbx": h["rbx"], "rcx": h["rcx"], "rdx": h["rdx"],
            "rsi": h["rsi"], "rdi": h["rdi"], "rbp": h["rbp"],
            "rsp": struct.unpack_from("<Q", hw, 0x1D8)[0],
            "r8":  h["r8"],  "r9":  h["r9"],  "r10": h["r10"], "r11": h["r11"],
            "r12": h["r12"], "r13": h["r13"], "r14": h["r14"], "r15": h["r15"],
            # Control
            "rip":    struct.unpack_from("<Q", hw, 0x178)[0],
            "rflags": struct.unpack_from("<Q", hw, 0x170)[0],
            "cr0":    struct.unpack_from("<Q", hw, 0x158)[0],
            "cr3":    struct.unpack_from("<Q", hw, 0x150)[0],
            "cr4":    struct.unpack_from("<Q", hw, 0x148)[0],
            "efer":   struct.unpack_from("<Q", hw, 0x0D0)[0],
            "dr6":    struct.unpack_from("<Q", hw, 0x168)[0],
            "dr7":    struct.unpack_from("<Q", hw, 0x160)[0],
            "cpl":    hw[0x0CB],
            # Segments — VMCB save area offsets minus 0x400
            "es":   seg(0x000), "cs":   seg(0x010), "ss":   seg(0x020),
            "ds":   seg(0x030), "fs":   seg(0x040), "gs":   seg(0x050),
            "gdtr": seg(0x060), "ldtr": seg(0x070), "idtr": seg(0x080),
            "tr":   seg(0x090),
            # Pending event / virtual interrupt — backend-neutral
            "pending_event": {
                "valid":     h.get("pending_event_valid", 0),
                "vector":    h.get("pending_event_vector", 0),
                "kind":      h.get("pending_event_kind", 0),
                "ec_valid":  h.get("pending_event_ec_valid", 0),
                "error_code": h.get("pending_event_error_code", 0),
            },
            "pending_vintr": {
                "pending": h.get("pending_vintr", 0),
                "vector":  h.get("pending_vintr_vector", 0),
            },
            "backend_id": h["backend_id"],
        }
        return regs

    def read_vram(self, offset: int, length: int) -> bytes:
        """Read from the raw VGA VRAM buffer (vs.memory) — the full 8 MB
        VBE backing store, in linear byte order.  Independent of the
        VGA aperture window (the 128 KB at GPA 0xA0000-0xBFFFF that
        guest CPU sees) — typically only a small fraction of VRAM is
        windowed at any moment, so this is the way to inspect things
        like Mode-X off-screen planes or VBE pages > 128 KB."""
        if length <= 0:
            return b""
        layout = _load_layout()
        # v7 payload: [exchange core][VRAM][VCRD][VOSA + struct head].  The VRAM
        # stream starts after the core, not after the struct head — the struct
        # moved to the trailing appendix.  Fall back to head_bytes so a v6 file
        # (struct head first) still decodes.
        head  = layout["vga"].get("core_bytes", layout["vga"]["head_bytes"])
        total = layout["vga"]["vram_bytes"]
        if offset < 0 or offset + length > total:
            raise ValueError(
                f"VRAM offset 0x{offset:X}..0x{offset+length:X} "
                f"out of bounds (0..0x{total:X})"
            )
        if self._vram_runs is None:
            tlv = self.find_tlv(VGA_MAGIC)
            if tlv is None:
                raise ValueError("no VGA TLV in snapshot")
            self._vram_runs = _build_rle_index(
                self.buf, tlv["payload_offset"] + head, total, ctx="VRAM"
            )
        return _read_rle_bytes(self.buf, self._vram_runs, offset, length,
                               ctx="VRAM")

    def read_ram(self, offset: int, length: int) -> bytes:
        """Read from the MAIN host buffer (guest_mem_base) linearly,
        ignoring EPT translation.  This is the actual RAM content at
        save time; the regions shadowed by VGAR (0xA0000-0xBFFFF) or
        PAM (0xC0000-0xFFFFF) may hold values that the guest CPU
        wouldn't see at the same GPA (use `read_gpa` for that view)."""
        if length <= 0:
            return b""
        total = self.header["guest_ram_mb"] * 1024 * 1024
        if offset < 0 or offset + length > total:
            raise ValueError(
                f"RAM offset 0x{offset:X}..0x{offset+length:X} "
                f"out of bounds (0..0x{total:X})"
            )
        if self._main_runs is None:
            self._main_runs = _build_main_buffer_index(self.buf, self.header)
        return _read_main_bytes(self.buf, self._main_runs, offset, length)

    def read_gpa(self, gpa: int, length: int,
                 warn=lambda msg: sys.stderr.write(msg + "\n")) -> bytes:
        """Read `length` bytes starting at L2 guest physical `gpa`.

        Returns bytes whose `i`-th element is what `mv_read8(gpa + i)`
        would return at snapshot save time.  For GPA ranges in device-
        backed kinds (VGAR / PRD0..F / SBIO / VBIOS) the bytes are
        filled with 0xDD and `warn` is invoked — those kinds live in
        device TLV payloads which are not yet decoded.  Unmapped GPAs
        (UNMP kind) fill with 0xFF, matching how guest_pages[idx]==NULL
        is treated by Memory Viewer.  Raises GpaUnmapped on GPA not
        covered by any EPT extent."""
        if length <= 0:
            return b""
        if self._main_runs is None:
            self._main_runs = _build_main_buffer_index(self.buf, self.header)
        # No EPT shadow at all => the producer has no second-level mapping to
        # record and the memory section IS linear guest physical RAM.  That is
        # the 86Box axis (osa_snap): it emulates the MMU in software, so there
        # is no EPT to shadow and an empty extent list is the correct, complete
        # answer -- not a truncated one.  Without this the reader would reject
        # every oracle-side snapshot as "GPA not covered", which is the one
        # thing that would make the two axes non-comparable.
        if not self.extents:
            return self.read_ram(gpa, length)
        out = bytearray()
        cur = gpa
        end = gpa + length
        while cur < end:
            ext = self._find_extent(cur)
            if ext is None:
                raise GpaUnmapped(f"GPA 0x{cur:X} not covered by any EPT extent")
            chunk = min(end - cur, ext["gpa_end"] - cur)
            if ext["kind_tag"] == 0x4E49414D:  # MAIN
                buf_off = ext["base_offset"] + (cur - ext["gpa_start"])
                out.extend(_read_main_bytes(self.buf, self._main_runs,
                                            buf_off, chunk))
            elif ext["kind_tag"] == 0x504D4E55:  # UNMP
                out.extend(b"\xFF" * chunk)
            else:
                out.extend(b"\xDD" * chunk)
                warn(f"snap_inspect: GPA 0x{cur:X}..0x{cur+chunk:X} in kind "
                     f"'{kind_str(ext['kind_tag'])}' — device-TLV decoding "
                     f"not implemented, filled with 0xDD")
            cur += chunk
        return bytes(out)

    def _find_extent(self, gpa: int) -> dict | None:
        for e in self.extents:
            if e["gpa_start"] <= gpa < e["gpa_end"]:
                return e
        return None


# ── Commands ─────────────────────────────────────────────────────────
def cmd_info(args: argparse.Namespace) -> None:
    buf = Path(args.file).read_bytes()
    h = parse_header(buf)
    validate_header(h)

    print(f"File:              {args.file}  ({len(buf):,} B on disk)")
    print(f"Magic / version:   '{magic_str(h['magic'])}' v{h['version']}")
    print(f"Slot ID:           {h['slot_id']} ({'debug' if h['slot_id'] == 0xFF else 'user'})")
    print(f"Valid flag:        {h['valid']}")
    print(f"Backend ID:        {h['backend_id']} "
          f"({BACKEND_NAMES.get(h['backend_id'], 'unknown')})")
    print(f"Save time:         {h['saved_time_str'] or '(unknown)'}")
    print(f"TSC at save:       0x{h['timestamp_tsc']:016X}")
    print(f"Label:             {h['label'] or '(none)'}")
    print(f"Guest RAM:         {h['guest_ram_mb']} MB")
    print(f"VGA VRAM:          {h['vga_vram_mb']} MB")
    print(f"PCI inv hash:      0x{h['pci_inventory_hash']:08X}")
    print(f"Disk topo hash:    0x{h['disk_topology_hash']:08X}")
    print(f"Save anchor:       0x{h['save_anchor_addr']:016X}")
    if h["cpu_signature"] or h["cpu_tsc_khz"] or any(h["cpu_vendor"]):
        vend = h["cpu_vendor"].decode("ascii", errors="replace")
        fam  = (h["cpu_signature"] >> 8) & 0xF
        mod  = (h["cpu_signature"] >> 4) & 0xF
        step = h["cpu_signature"] & 0xF
        khz  = h["cpu_tsc_khz"]
        print(f"Guest CPU:         {vend} sig=0x{h['cpu_signature']:08X} "
              f"(fam {fam} mod {mod} step {step})")
        print(f"  CPUID.1 EDX/ECX: 0x{h['cpu_features_edx']:08X} / "
              f"0x{h['cpu_features_ecx']:08X}")
        print(f"  Time base:       {khz:,} kHz ({khz/1000:.1f} MHz)")
    else:
        print("Guest CPU:         (not stated — 옛 파일이거나 그 축이 안 채웠다)")
    print(f"Mode:              kind={h['mode_kind']} bpp={h['mode_bpp']} "
          f"{h['mode_w']}x{h['mode_h']}")
    print()
    print(f"Layout:")
    print(f"  +0x000  header                512 B")
    print(f"  +0x{h['hw_state_offset']:03X}  hw_state              {h['hw_state_size']} B")
    print(f"  +0x{h['device_section_offset']:03X}  device TLV stream     "
          f"{h['ept_shadow_offset'] - h['device_section_offset']:,} B")
    print(f"  +0x{h['ept_shadow_offset']:X}  EPT shadow            {h['ept_shadow_size']:,} B")
    print(f"  +0x{h['memory_offset']:X}  memory (zero-RLE)     "
          f"{(h['thumb_offset'] or h['file_size']) - h['memory_offset']:,} B")
    if h["thumb_offset"]:
        print(f"  +0x{h['thumb_offset']:X}  thumbnail (RGB)       "
              f"{h['thumb_size']:,} B ({h['thumb_w']}x{h['thumb_h']})")
    print(f"  file_size:       {h['file_size']:,} B")
    print()

    # Device TLV stream
    tlvs = walk_device_tlv(buf, h["device_section_offset"])
    print(f"Device modules ({len(tlvs)} found):")
    print(f"  {'magic':<10} {'name':<14} {'ver':<5} {'fingerprint':<12} {'size':>10}")
    for t in tlvs:
        name = DEVICE_MAGIC_NAMES.get(t["magic"], "?")
        print(f"  {magic_str(t['magic']):<10} {name:<14} {t['version']:<5} "
              f"0x{t['fingerprint']:08X}   {t['payload_size']:>10,}")
    print()

    # EPT extents summary
    extents = read_ept_extents(buf, h)
    print(f"EPT extents:       {len(extents)} records")
    if extents:
        kinds = {}
        total_pages = 0
        for e in extents:
            kinds[e["kind_tag"]] = kinds.get(e["kind_tag"], 0) + e["page_count"]
            total_pages += e["page_count"]
        print(f"  total mapped pages: {total_pages:,} "
              f"({total_pages * GUEST_PAGE_SIZE // (1024*1024)} MB)")
        for tag, pages in sorted(kinds.items(), key=lambda x: -x[1]):
            print(f"  {kind_str(tag):<8} {pages:>8,} pages "
                  f"({pages * GUEST_PAGE_SIZE // 1024:,} KB)")


def cmd_ept(args: argparse.Namespace) -> None:
    buf = Path(args.file).read_bytes()
    h = parse_header(buf)
    validate_header(h)
    extents = read_ept_extents(buf, h)

    gpa_filter = None
    if args.gpa is not None:
        gpa_filter = int(args.gpa, 0)

    print(f"{'#':>4}  {'kind':<6} {'gpa_start':>10}  {'gpa_end':>10}  "
          f"{'pages':>7}  {'base_off':>10}  perm")
    for i, e in enumerate(extents):
        if gpa_filter is not None and not (
            e["gpa_start"] <= gpa_filter < e["gpa_end"]
        ):
            continue
        print(f"{i:>4}  {kind_str(e['kind_tag']):<6} "
              f"0x{e['gpa_start']:08X}  0x{e['gpa_end']:08X}  "
              f"{e['page_count']:>7}  0x{e['base_offset']:08X}  "
              f"{perm_str(e['perm'])}")


# ── Zero-RLE stream parser ───────────────────────────────────────────
#
# Reused for any buffer that L1 writes via snapshot_save_pages_rle:
# the main guest RAM section, VGA VRAM (inside the VGA TLV), PAM dram
# regions (inside the i440fx TLV), etc.  Format per record:
#     u32 zero_pages
#     u32 data_pages
#     u8[data_pages * 4096]   (only if data_pages > 0)
# Repeats until the cumulative page count covers `total_bytes`.

def _build_rle_index(buf: bytes, stream_off: int,
                     total_bytes: int, ctx: str = "RLE"):
    """Walk a zero-RLE stream starting at `stream_off`, return a list of
    (buffer_offset, length, file_payload_off) tuples covering exactly
    `total_bytes` bytes of the reconstructed buffer.  `file_payload_off`
    is -1 for zero runs.  `ctx` is used in error messages."""
    runs = []
    file_off = stream_off
    buf_off = 0
    while buf_off < total_bytes:
        if file_off + 8 > len(buf):
            sys.exit(f"snap_inspect: {ctx}: RLE stream truncated")
        z, d = struct.unpack_from("<II", buf, file_off)
        file_off += 8
        if z:
            runs.append((buf_off, z * GUEST_PAGE_SIZE, -1))
            buf_off += z * GUEST_PAGE_SIZE
        if d:
            data_bytes = d * GUEST_PAGE_SIZE
            if file_off + data_bytes > len(buf):
                sys.exit(f"snap_inspect: {ctx}: RLE payload past EOF")
            runs.append((buf_off, data_bytes, file_off))
            file_off += data_bytes
            buf_off += data_bytes
        if z == 0 and d == 0:
            sys.exit(f"snap_inspect: {ctx}: RLE stuck (z=d=0)")
    return runs


def _read_rle_bytes(buf: bytes, runs: list, buf_off: int,
                    length: int, ctx: str = "RLE") -> bytes:
    """Read `length` bytes from the RLE-decoded buffer at `buf_off`."""
    out = bytearray()
    remaining = length
    cur = buf_off
    for start, run_len, payload_off in runs:
        if remaining <= 0:
            break
        if cur >= start + run_len:
            continue
        if cur < start:
            sys.exit(f"snap_inspect: {ctx}: offset 0x{cur:x} falls in gap")
        local = cur - start
        chunk = min(remaining, run_len - local)
        if payload_off < 0:
            out.extend(b"\x00" * chunk)
        else:
            out.extend(buf[payload_off + local : payload_off + local + chunk])
        cur += chunk
        remaining -= chunk
    if remaining > 0:
        sys.exit(f"snap_inspect: {ctx}: range past end of buffer "
                 f"(short by {remaining} bytes)")
    return bytes(out)


# Backwards-compatible aliases — the Snapshot class still names its
# private MAIN-buffer index `_main_runs`, and a couple of call sites
# (cmd_mem fallback path) read through these names.
def _build_main_buffer_index(buf, h):
    return _build_rle_index(buf, h["memory_offset"],
                            h["guest_ram_mb"] * 1024 * 1024, ctx="MAIN")

def _read_main_bytes(buf, runs, off, length):
    return _read_rle_bytes(buf, runs, off, length, ctx="MAIN")


def _print_or_save(data: bytes, base_addr: int, args) -> None:
    """Hex dump to stdout or write to file — shared by mem/ram/vram/buf."""
    if args.out:
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_bytes(data)
        print(f"wrote {len(data)} bytes -> {out_path}")
    else:
        for i in range(0, len(data), 16):
            chunk = data[i : i + 16]
            hex_part = " ".join(f"{b:02X}" for b in chunk)
            ascii_part = "".join(
                chr(b) if 0x20 <= b < 0x7F else "." for b in chunk
            )
            print(f"{base_addr + i:08X}  {hex_part:<48s}  {ascii_part}")


def cmd_ram(args: argparse.Namespace) -> None:
    """Read raw MAIN buffer (guest_mem_base) by linear offset.

    Unlike `mem`, this is NOT a guest CPU view — there's no EPT
    translation.  Useful for inspecting bytes underneath VGAR/PAM
    shadows or simply for working in host-buffer coordinates instead
    of GPAs.  In 0..0xA0000 and 0x100000..(RAM-size) the result happens
    to match what `mem` returns for the same address (because MAIN
    extents map those GPA ranges 1:1)."""
    offset = int(args.offset, 0)
    length = int(args.length, 0)
    if length <= 0:
        sys.exit("snap_inspect: ram: length must be positive")
    snap = Snapshot.from_file(args.file)
    try:
        data = snap.read_ram(offset, length)
    except ValueError as e:
        sys.exit(f"snap_inspect: ram: {e}")
    _print_or_save(data, offset, args)


def cmd_regs(args: argparse.Namespace) -> None:
    """Print CPU register state from the snapshot's hw_state section.

    `--raw` dumps the 512-byte hw_state buffer as a hex grid instead —
    useful when comparing two snapshots field-by-field without the
    decoder filtering anything out."""
    snap = Snapshot.from_file(args.file)
    if args.raw:
        hw = snap.hw_state()
        for i in range(0, len(hw), 16):
            hex_part = " ".join(f"{b:02X}" for b in hw[i : i + 16])
            print(f"{i:04X}  {hex_part}")
        return

    try:
        r = snap.read_regs()
    except NotImplementedError as e:
        sys.exit(str(e))

    # Header line — mode at a glance (real vs protected vs long).
    mode = "real"
    if r["cr0"] & 0x1:
        if r["efer"] & (1 << 10):  # LMA
            mode = "long"
        else:
            mode = "protected"
    backend = BACKEND_NAMES.get(r["backend_id"], f"?{r['backend_id']}")
    print(f"CPU state — backend={backend}, mode={mode}, CPL={r['cpl']}")
    print(f"  RIP    = {r['rip']:016X}  ({r['cs']['sel']:04X}:{r['rip']&0xFFFFFFFF:08X})")
    print(f"  RFLAGS = {r['rflags']:016X}")
    print()
    print(f"  RAX={r['rax']:016X}  RBX={r['rbx']:016X}  "
          f"RCX={r['rcx']:016X}  RDX={r['rdx']:016X}")
    print(f"  RSI={r['rsi']:016X}  RDI={r['rdi']:016X}  "
          f"RBP={r['rbp']:016X}  RSP={r['rsp']:016X}")
    print(f"  R8 ={r['r8']:016X}  R9 ={r['r9']:016X}  "
          f"R10={r['r10']:016X}  R11={r['r11']:016X}")
    print(f"  R12={r['r12']:016X}  R13={r['r13']:016X}  "
          f"R14={r['r14']:016X}  R15={r['r15']:016X}")
    print()
    print(f"  CR0={r['cr0']:016X}  CR3={r['cr3']:016X}  CR4={r['cr4']:016X}")
    print(f"  EFER={r['efer']:016X}  DR6={r['dr6']:016X}  DR7={r['dr7']:016X}")
    print()
    print("  Segments:")
    for sname in ["cs", "ds", "es", "ss", "fs", "gs"]:
        s = r[sname]
        print(f"    {sname.upper():4s}sel={s['sel']:04X}  base={s['base']:016X}  "
              f"limit={s['limit']:08X}  attr={s['attr']:04X}")
    print("  Descriptors:")
    for tname in ["gdtr", "ldtr", "idtr", "tr"]:
        s = r[tname]
        # gdtr/idtr have no selector, ldtr/tr do
        print(f"    {tname.upper():4s}sel={s['sel']:04X}  base={s['base']:016X}  "
              f"limit={s['limit']:08X}")

    pe = r["pending_event"]
    pv = r["pending_vintr"]
    if pe["valid"] or pv["pending"]:
        print()
        print("  Pending injections:")
        if pe["valid"]:
            print(f"    event  vec={pe['vector']:02X} kind={pe['kind']} "
                  f"ec_valid={pe['ec_valid']} ec=0x{pe['error_code']:08X}")
        if pv["pending"]:
            print(f"    vintr  vec={pv['vector']:02X}")


def cmd_mod(args: argparse.Namespace) -> None:
    """Inspect device-TLV stream.

    No selector → list all 19 modules (alias for the device-modules
    table that `info` prints).  Pass MAGIC (name or 4-byte tag) to
    dump one module's raw payload as hex (or `--out FILE` to save it).
    The raw bytes are the device's snapshot struct followed by any
    streamed extras (e.g. VRAM RLE for VGA, PAM RLE for i440fx).  See
    `vram` for a decoded view of the VGA payload."""
    snap = Snapshot.from_file(args.file)

    if args.magic is None:
        print(f"{'magic':<10} {'name':<14} {'ver':<5} {'fingerprint':<12} {'size':>10}")
        for t in snap.tlvs():
            name = DEVICE_MAGIC_NAMES.get(t["magic"], "?")
            print(f"{magic_str(t['magic']):<10} {name:<14} {t['version']:<5} "
                  f"0x{t['fingerprint']:08X}   {t['payload_size']:>10,}")
        return

    # Resolve MAGIC: human name (e.g. "vga", "pic"), 4-char ASCII tag,
    # or numeric.
    mstr = args.magic.lower()
    magic_int = None
    name_to_magic = {v: k for k, v in DEVICE_MAGIC_NAMES.items()}
    if mstr in name_to_magic:
        magic_int = name_to_magic[mstr]
    elif len(args.magic) == 4 and not args.magic.startswith("0x"):
        magic_int = int.from_bytes(args.magic.encode("ascii"), "little")
    else:
        try:
            magic_int = int(args.magic, 0)
        except ValueError:
            sys.exit(f"snap_inspect: mod: unknown selector '{args.magic}' "
                     f"(valid names: {', '.join(sorted(name_to_magic))})")

    tlv = snap.find_tlv(magic_int)
    if tlv is None:
        sys.exit(f"snap_inspect: mod: no TLV with magic "
                 f"'{magic_str(magic_int)}' / 0x{magic_int:08X}")

    payload = bytes(snap.buf[tlv["payload_offset"] :
                             tlv["payload_offset"] + tlv["payload_size"]])
    if args.out:
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_bytes(payload)
        print(f"wrote {len(payload)} bytes "
              f"({magic_str(magic_int)} payload) -> {out_path}")
    else:
        for i in range(0, len(payload), 16):
            chunk = payload[i : i + 16]
            hex_part = " ".join(f"{b:02X}" for b in chunk)
            ascii_part = "".join(
                chr(b) if 0x20 <= b < 0x7F else "." for b in chunk
            )
            print(f"{i:08X}  {hex_part:<48s}  {ascii_part}")


def cmd_vram(args: argparse.Namespace) -> None:
    """Read raw VGA VRAM (vs.memory) by linear offset.

    Independent of EPT — the guest only sees a 128 KB window of VRAM
    through 0xA0000-0xBFFFF at any moment, but VRAM itself is 8 MB.
    Use this to inspect Mode-X planes, off-screen render targets, or
    VBE pages > 128 KB."""
    offset = int(args.offset, 0)
    length = int(args.length, 0)
    if length <= 0:
        sys.exit("snap_inspect: vram: length must be positive")
    snap = Snapshot.from_file(args.file)
    try:
        data = snap.read_vram(offset, length)
    except ValueError as e:
        sys.exit(f"snap_inspect: vram: {e}")
    _print_or_save(data, offset, args)


def cmd_buf(args: argparse.Namespace) -> None:
    """Read an arbitrary kind buffer by linear offset.

    KIND is the same tag as EPT extents use: MAIN, VGAR, SBIO, VBIOS,
    PRD0..PRDF.  Right now only MAIN and VGAR have decoders (aliases
    for `ram` and `vram`); the others print a "decoder not implemented"
    error pointing at the device whose TLV would need to be parsed."""
    kind = args.kind.upper()
    offset = int(args.offset, 0)
    length = int(args.length, 0)
    if length <= 0:
        sys.exit("snap_inspect: buf: length must be positive")
    snap = Snapshot.from_file(args.file)
    try:
        if kind == "MAIN":
            data = snap.read_ram(offset, length)
        elif kind == "VGAR":
            data = snap.read_vram(offset, length)
        else:
            owner = {
                "SBIO":  "SeaBIOS ROM (decoder pending — lives in PCI/i440fx TLV)",
                "VBIOS": "VGA option ROM (decoder pending — lives in VGA TLV)",
            }.get(kind, f"PAM region (decoder pending — lives in i440fx TLV)" if kind.startswith("PRD") else None)
            if owner is None:
                sys.exit(f"snap_inspect: buf: unknown kind '{kind}' "
                         f"(MAIN | VGAR | SBIO | VBIOS | PRD0..PRDF)")
            sys.exit(f"snap_inspect: buf: kind '{kind}' not implemented — "
                     f"{owner}")
    except ValueError as e:
        sys.exit(f"snap_inspect: buf: {e}")
    _print_or_save(data, offset, args)


def cmd_mem(args: argparse.Namespace) -> None:
    """Read guest physical memory from a snapshot file.

    Byte-identical to Memory Viewer's mv_read8 at snapshot save time —
    zero L0/QEMU involvement.  Device-backed kinds (VGAR/PRD/SBIO/VBIOS)
    show as 0xDD placeholders with stderr warning."""
    gpa    = int(args.gpa, 0)
    length = int(args.length, 0)
    if length <= 0:
        sys.exit("snap_inspect: mem: length must be positive")

    snap = Snapshot.from_file(args.file)
    try:
        data = snap.read_gpa(gpa, length)
    except GpaUnmapped as e:
        sys.exit(f"snap_inspect: mem: {e}")
    _print_or_save(data, gpa, args)


def main() -> None:
    p = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    sub = p.add_subparsers(dest="cmd", required=True)

    sp = sub.add_parser("info", help="header + module list + EPT summary")
    sp.add_argument("file", help="snapshot .BIN file")
    sp.set_defaults(func=cmd_info)

    sp = sub.add_parser("ept", help="dump EPT extent records")
    sp.add_argument("file", help="snapshot .BIN file")
    sp.add_argument("--gpa", default=None,
                    help="filter to extent containing this GPA (hex/dec)")
    sp.set_defaults(func=cmd_ept)

    sp = sub.add_parser("mem", help="guest CPU view (GPA, EPT-translated)")
    sp.add_argument("file")
    sp.add_argument("gpa", help="guest physical address (hex/dec)")
    sp.add_argument("length", help="byte count")
    sp.add_argument("out", nargs="?", default=None,
                    help="output file (omit for hex dump)")
    sp.set_defaults(func=cmd_mem)

    sp = sub.add_parser("ram", help="raw MAIN buffer (linear offset, no EPT)")
    sp.add_argument("file")
    sp.add_argument("offset", help="byte offset into guest_mem_base (hex/dec)")
    sp.add_argument("length", help="byte count")
    sp.add_argument("out", nargs="?", default=None,
                    help="output file (omit for hex dump)")
    sp.set_defaults(func=cmd_ram)

    sp = sub.add_parser("vram", help="raw VGA VRAM (8 MB, linear offset)")
    sp.add_argument("file")
    sp.add_argument("offset", help="byte offset into VRAM (hex/dec)")
    sp.add_argument("length", help="byte count")
    sp.add_argument("out", nargs="?", default=None,
                    help="output file (omit for hex dump)")
    sp.set_defaults(func=cmd_vram)

    sp = sub.add_parser("buf",
                        help="raw kind buffer (MAIN | VGAR | SBIO | VBIOS | "
                             "PRD0..PRDF)")
    sp.add_argument("file")
    sp.add_argument("kind", help="EPT kind tag")
    sp.add_argument("offset", help="byte offset into the kind's buffer "
                                   "(hex/dec)")
    sp.add_argument("length", help="byte count")
    sp.add_argument("out", nargs="?", default=None,
                    help="output file (omit for hex dump)")
    sp.set_defaults(func=cmd_buf)

    sp = sub.add_parser("regs", help="CPU registers (RIP, GPRs, segs, CR, ...)")
    sp.add_argument("file")
    sp.add_argument("--raw", action="store_true",
                    help="dump raw 512-byte hw_state instead of decoded fields")
    sp.set_defaults(func=cmd_regs)

    sp = sub.add_parser("mod",
                        help="device-TLV inspection (list / raw payload)")
    sp.add_argument("file")
    sp.add_argument("magic", nargs="?", default=None,
                    help="module name (vga, pic, ...) or 4-char tag "
                         "(VGA , PIC ) — omit to list all modules")
    sp.add_argument("--out", default=None,
                    help="write raw payload to file (omit for hex dump)")
    sp.set_defaults(func=cmd_mod)

    args = p.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
