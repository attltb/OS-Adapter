#!/usr/bin/env python3
"""eltorito-extract.py — pull an ISO's El Torito boot image out to a file.

Why this exists: several period install CDs (e.g. the Korean Windows 95 OSR2
disc) are bootable via El Torito *floppy emulation* — the catalog points at a
plain 1.44M floppy image embedded in the ISO, and the BIOS boots it as drive
A:.  Our stack does exactly that (SeaBIOS CONFIG_CDROM_EMU).  The 86Box oracle
machine's period AMI BIOS, however, has no ATAPI entry in its boot sequence and
stops at "DISK BOOT FAILURE", so an install scenario can never start there.

Extracting that same image and attaching it to the oracle's floppy A: runs the
IDENTICAL bytes the CD boot would have emulated, which keeps the axis honest:
the difference is only *how the boot sector is delivered*, not what runs.

Usage:
    tools/eltorito-extract.py <iso> <out.img>

Prints the output path on success.  Exits 1 (with a reason on stderr) when the
ISO has no El Torito record, or its entry is "no emulation" — that shape has no
floppy image to hand over and needs a different approach.
"""
import struct
import sys

# El Torito boot media types (Boot Catalog, initial/default entry byte 1, low nibble)
MEDIA = {
    0: "no emulation",
    1: "1.2M floppy",
    2: "1.44M floppy",
    3: "2.88M floppy",
    4: "hard disk",
}
FLOPPY_SECTORS = {1: 1200 * 1024, 2: 1440 * 1024, 3: 2880 * 1024}
CD_SECTOR = 2048


def die(msg):
    sys.stderr.write("eltorito-extract: %s\n" % msg)
    raise SystemExit(1)


def main():
    if len(sys.argv) != 3:
        die("usage: eltorito-extract.py <iso> <out.img>")
    iso, out = sys.argv[1], sys.argv[2]

    with open(iso, "rb") as f:
        # Boot Record Volume Descriptor lives at sector 17 by spec.
        f.seek(17 * CD_SECTOR)
        br = f.read(CD_SECTOR)
        if len(br) < CD_SECTOR or br[0] != 0 or br[1:6] != b"CD001":
            die("%s: no Boot Record Volume Descriptor (not El Torito bootable)" % iso)
        if br[7:7 + 23].rstrip(b"\0") != b"EL TORITO SPECIFICATION":
            die("%s: boot record is not EL TORITO" % iso)

        cat_lba = struct.unpack("<I", br[0x47:0x4B])[0]
        f.seek(cat_lba * CD_SECTOR)
        cat = f.read(CD_SECTOR)

        # Validation entry (32 B) then the initial/default entry (32 B).
        entry = cat[32:64]
        if entry[0] != 0x88:
            die("%s: initial catalog entry is not bootable (0x%02x)" % (iso, entry[0]))
        media = entry[1] & 0x0F
        img_lba = struct.unpack("<I", entry[8:12])[0]

        if media not in FLOPPY_SECTORS:
            die("%s: boot media type %d (%s) — no floppy image to extract"
                % (iso, media, MEDIA.get(media, "?")))

        size = FLOPPY_SECTORS[media]
        f.seek(img_lba * CD_SECTOR)
        data = f.read(size)
        if len(data) != size:
            die("%s: boot image truncated (%d of %d bytes at LBA %d)"
                % (iso, len(data), size, img_lba))

    with open(out, "wb") as g:
        g.write(data)
    sys.stderr.write("eltorito-extract: %s -> %s (%s, LBA %d, %d bytes)\n"
                     % (iso, out, MEDIA[media], img_lba, size))
    print(out)


if __name__ == "__main__":
    main()
