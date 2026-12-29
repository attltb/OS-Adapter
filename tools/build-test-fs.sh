#!/usr/bin/env bash
# Build a small test filesystem image for fs_volume verification.
#
# Usage:
#   tools/build-test-fs.sh [--gpt [--guid <partition guid>]] <fs-type> <out-image> <size> <label> [content-dir]
#
# --gpt:       wrap the filesystem in a GPT disk with a single partition
#              spanning sectors 2048..(end-33).  Without this flag the
#              image is a naked "superfloppy" with the FS at LBA 0.
# fs-type:     ext4 | ntfs
# out-image:   path to the .img file to write (overwritten if exists)
# size:        raw image size, e.g. 32M / 64M (passed verbatim to qemu-img;
#              with --gpt this is the *total* disk size, partition gets
#              ~1MB less for the GPT structures)
# label:       volume label (mkfs -L); also used as GPT partition name
# content-dir: optional directory whose contents are seeded into the
#              filesystem at creation time.  ext4 uses mkfs.ext4 -d;
#              NTFS support seeds via ntfscp (subdirectories flatten to
#              "subdir_<file>" — mkntfs has no -d option).
#
# Used by Makefile to keep stage 2/3 file-picker test material self-
# contained — no host-disk passthrough or sudo loop-mount required for
# basic verification.

set -euo pipefail

GPT_WRAP=0; PART_GUID=
while [[ $# -gt 0 ]]; do
    case "$1" in
        --gpt) GPT_WRAP=1; shift ;;
        --guid) PART_GUID=$2; shift 2 ;;      # the partition's unique GUID (default: random)
        --)    shift; break ;;
        -*)    echo "unknown flag: $1" >&2; exit 2 ;;
        *)     break ;;
    esac
done

if [[ $# -lt 4 ]]; then
    echo "usage: $0 [--gpt] <ext4|ntfs> <out> <size> <label> [content-dir]" >&2
    exit 2
fi

FS_TYPE="$1"
OUT="$2"
SIZE="$3"
LABEL="$4"
CONTENT_DIR="${5:-}"

build_raw_fs() {
    local target="$1"
    case "$FS_TYPE" in
        ext4)
            local opts=(-F -L "$LABEL" -E nodiscard)
            if [[ -n "$CONTENT_DIR" && -d "$CONTENT_DIR" ]]; then
                # mkfs.ext4 -d seeds the FS from a host directory at format
                # time.  Available since e2fsprogs 1.43 (Ubuntu 18.04+).
                opts+=(-d "$CONTENT_DIR")
            fi
            mkfs.ext4 "${opts[@]}" "$target" >/dev/null
            # The volume holds COPIES — a read-only source file must not make its
            # copy read-only.  Floppy media open O_RDWR (guest write-back, picker
            # swap), and under `make new` the VMM runs as the user, so a 0444 copy
            # failed with EACCES → "Live insert failed" (2026-10-25: TB35's
            # TABAK.IMG is -r--r--r-- in the osmedia tree).  mkfs -d copies modes verbatim;
            # add u+w inside the image to just those inodes, sources untouched.
            if [[ -n "$CONTENT_DIR" && -d "$CONTENT_DIR" ]]; then
                local cmds; cmds=$(mktemp)
                (cd "$CONTENT_DIR" && find . -mindepth 1 ! -perm -u+w -printf '%P %m %y\n') |
                    while read -r rel mode kind; do
                        local tbits; [[ "$kind" == d ]] && tbits=040000 || tbits=0100000
                        printf 'set_inode_field "/%s" mode 0%o\n' "$rel" $(( tbits | 8#$mode | 8#200 ))
                    done > "$cmds"
                [[ -s "$cmds" ]] && debugfs -w -f "$cmds" "$target" >/dev/null 2>&1
                rm -f "$cmds"
            fi
            ;;
        ntfs)
            # mkntfs has no -d option, so format then populate via ntfscp
            # (ntfsprogs) — works without sudo, no FUSE mount required.
            # ntfscp handles one file at a time and only into the root
            # directory; subdirectories are flattened to "subdir_<file>"
            # so the test image still exposes both files at root for the
            # picker verification block.
            mkntfs -F -L "$LABEL" --quick "$target" >/dev/null
            if [[ -n "$CONTENT_DIR" && -d "$CONTENT_DIR" ]] && command -v ntfscp >/dev/null; then
                (cd "$CONTENT_DIR" && find . -type f) | while read -r rel; do
                    rel="${rel#./}"
                    local dst="/${rel//\//_}"
                    ntfscp "$target" "$CONTENT_DIR/$rel" "$dst" >/dev/null
                done
            elif [[ -n "$CONTENT_DIR" ]]; then
                echo "warning: ntfscp not available — image left empty" >&2
            fi
            ;;
        *)
            echo "unsupported fs type: $FS_TYPE" >&2
            exit 1
            ;;
    esac
}

mkdir -p "$(dirname "$OUT")"

if [[ "$GPT_WRAP" == "1" ]]; then
    command -v sgdisk >/dev/null || { echo "ERROR: sgdisk not found" >&2; exit 1; }

    # 1) Allocate the container at the requested total size.
    qemu-img create -f raw "$OUT" "$SIZE" >/dev/null

    # 2) Lay down GPT: protective MBR + primary header/table + one Linux
    #    filesystem partition (type GUID 0FC63DAF-...) from sector 2048
    #    to the last available sector, then backup table/header.  sgdisk
    #    chooses the backup location.
    sgdisk --clear -n "1:2048:0" -t "1:8300" -c "1:$LABEL" ${PART_GUID:+-u "1:$PART_GUID"} "$OUT" >/dev/null

    # 3) Query the actual partition extents — `0` end-token resolves to
    #    "last available sector" which depends on disk size.
    PART_START=$(sgdisk -i 1 "$OUT" | awk '/^First sector:/ {print $3}')
    PART_END=$(sgdisk   -i 1 "$OUT" | awk '/^Last sector:/  {print $3}')
    PART_SECTORS=$((PART_END - PART_START + 1))
    PART_BYTES=$((PART_SECTORS * 512))

    # 4) Build the raw FS into a temp file sized exactly to the partition,
    #    then blit it into the container at the partition offset.  No
    #    loop mount / sudo — pure file ops.  losetup -P (the alternative)
    #    requires root and a free /dev/loop slot, both painful in CI.
    TMP=$(mktemp -p "$(dirname "$OUT")" .build-test-fs.XXXXXX)     # beside the image: /tmp may be a small tmpfs
    trap 'rm -f "$TMP"' EXIT
    qemu-img create -f raw "$TMP" "$PART_BYTES" >/dev/null
    build_raw_fs "$TMP"
    # conv=sparse: the output stays sparse (qemu-img made it so) — without it the copy
    # writes the partition's free space as zeros and the image costs its full size on disk.
    dd if="$TMP" of="$OUT" bs=1M oflag=seek_bytes seek=$(( PART_START * 512 )) \
       conv=notrunc,sparse status=none
    rm -f "$TMP"
    trap - EXIT

    echo "built $FS_TYPE inside GPT: $OUT  ($SIZE total, partition LBA $PART_START..$PART_END, label '$LABEL')"
else
    qemu-img create -f raw "$OUT" "$SIZE" >/dev/null
    build_raw_fs "$OUT"
    echo "built $FS_TYPE image: $OUT  ($SIZE, label '$LABEL')"
fi
