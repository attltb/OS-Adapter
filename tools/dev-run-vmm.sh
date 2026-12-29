#!/usr/bin/env bash
# dev-run-vmm.sh — run a dev-box VMM (make new / new-drm) on a MACHINE FOLDER
# (docs/platform/DESIGN-INSTALL-LAYOUT.md): the folder IS the VMM's META — handed over
# as META_MOUNT, a plain directory, no mount and no boot disk; the guest's own disks
# are image files in its disks/ ($OSA_POOL — opened raw by the VMM, user-owned;
# docs/platform/DESIGN-GUEST-DISK.md).  (Until 2026-11-13 META was a FAT partition in
# a boot image and this script offset-mounted it.)
#
#   ROOT (make new / new-drm via sudo) — ISOLATED:
#     Run inside a private mount namespace (unshare --mount), so every mount below is
#     invisible to the host desktop (Xubuntu/Thunar/udisks) and torn down when the
#     namespace exits.  The VMM itself is dropped back to the invoking user (so SDL/X
#     works); only the mounts are privileged.  The DRM VMM stays root (DRM master,
#     /dev/input) — what it wrote in the run folder is handed back to you on exit.
#     EXTRA host disks (KVM_HOST_DISKS — the Picker's CD/library volumes) are
#     losetup -fP'd here so they gain kernel partition nodes, and their data
#     partitions are pre-mounted into the namespace; the dropped VMM then ADOPTS
#     those mounts (pxh_partition_acquire step 2) to browse them without needing
#     mount privilege itself.  Without this, file-backed host disks have no
#     /sys/block partition node → find_part_dev fails → the Picker shows the volume
#     but "(no files)".  (The appliance/new-qemu gets real /dev/vdbN nodes for free;
#     this brings `make new` to parity.)
#
#   NON-ROOT (test path, no sudo) — just runs the VMM on the folder.
#
# Usage: dev-run-vmm.sh <machine-dir> <vmm-binary> [vmm-args...]
set -u
MACHINE="${1:?usage: dev-run-vmm.sh <machine-dir> <vmm> [args...]}"; shift
VMM="${1:?usage: dev-run-vmm.sh <machine-dir> <vmm> [args...]}"; shift
[ -d "$MACHINE" ] || { echo "dev-run-vmm: $MACHINE is not a machine folder" >&2; exit 2; }
if [ -d "$MACHINE/machines" ]; then
    # An install folder ([install] boot = manager — Makefile run-install-dir): OS Adapter
    # Manager, whose own settings live in manager/ (vmm_main manager_main).
    export OSA_MANAGER=1 OSA_INSTALL="$MACHINE" META_MOUNT="$MACHINE/manager" OSA_ASSETS="$MACHINE/boot"
    echo "dev-run-vmm: OS Adapter Manager in install folder $MACHINE"
else
    export META_MOUNT="$MACHINE"
    # The run's disk pool (DESIGN-INSTALL-LAYOUT.md): its disks/ — unless the caller handed one.
    export OSA_POOL="${OSA_POOL:-$MACHINE/disks}"
    echo "dev-run-vmm: META = machine folder $MACHINE · disk pool $OSA_POOL"
fi

# ------------------------------------------------------------------ #
# ROOT: isolated private namespace                                                          #
# ------------------------------------------------------------------ #
if [ "$(id -u)" = 0 ]; then
    # Re-exec into a private mount namespace once, so every mount below is invisible
    # to the host and is dropped automatically when this process tree exits.
    if [ -z "${DRV_IN_NS:-}" ]; then
        exec unshare --mount --propagation private \
            env DRV_IN_NS=1 "$0" "$MACHINE" "$VMM" "$@"
    fi

    U=${SUDO_UID:-0}; G=${SUDO_GID:-0}
    # File-backed EXTRA host disks (KVM_HOST_DISKS — the Picker's CD/library
    # volumes; the guest C: is $OSA_POOL/C.IMG, not one of these) have no kernel partition
    # nodes, so the VMM's on-demand mount (pxh_partition_acquire -> find_part_dev
    # -> /sys/block/<dev>/<part>) can't browse them: the Picker shows the volume
    # but "(no files)".  losetup -fP each so the kernel makes /dev/loopNpM nodes,
    # then PRE-MOUNT their data partitions read/write INTO this private namespace.
    # ★rw, not ro: floppy media open writable (guest write-back, live disk swap),
    # and the dropped VMM can't remount_rw an ro mount (EPERM) — with ro the
    # floppy failed `image_disk_create` and the guest booted with A: empty.
    # rw falls back to ro for read-only filesystems (ISO).
    # The VMM — dropped to the invoking user below — then ADOPTS the mount
    # (pxh_partition_acquire step 2, mount_lookup on /proc/mounts, no mount(2)),
    # so browsing works without the VMM itself holding mount privilege.  Loops +
    # nodes are chowned to the user so the dropped VMM can open them raw; all
    # isolated in the namespace and the udev rule keeps the desktop off them.
    OSA_LOOPS=""
    osa_setup_host_disks() {
        case "${KVM_HOST_DISKS:-}" in ""|none) return 0 ;; esac
        local out="" spec path tags ro LOOP p ptype mpt
        local oldifs="$IFS"; IFS=,
        set -- $KVM_HOST_DISKS; IFS="$oldifs"
        for spec in "$@"; do
            [ -n "$spec" ] || continue
            path=${spec%%:*}; tags=${spec#"$path"}          # tags: :usb · :discard
            # :discard = a picker-only library disk the guest must never write (config.py /
            # DESIGN-MEDIA-LIBRARY.md): a READ-ONLY loop and ro mounts, so not even the VMM can —
            # guest writes into an image inserted from it go to the VMM's overlay instead.
            # :cow=<ovl> (§lib-cow) = a guest-slot library disk whose writes go to the VMM's
            # copy-on-write overlay — the image itself is read-only too.
            ro=""; case "$tags" in *:discard*|*:cow=*) ro="-r" ;; esac
            if [ ! -f "$path" ]; then out="$out${out:+,}$spec"; continue; fi   # already a device
            for sl in $(losetup -j "$path" 2>/dev/null | cut -d: -f1); do losetup -d "$sl" 2>/dev/null; done
            LOOP=$(losetup $ro -fP --show "$path" 2>/dev/null) || { out="$out${out:+,}$spec"; continue; }
            OSA_LOOPS="$OSA_LOOPS $LOOP"
            chown "$U:$G" "$LOOP" 2>/dev/null
            for _ in 1 2 3 4 5; do ls "${LOOP}p"* >/dev/null 2>&1 && break; sleep 0.2; done
            for p in "${LOOP}p"*; do
                [ -b "$p" ] || continue
                chown "$U:$G" "$p" 2>/dev/null
                ptype=$(blkid -o value -s TYPE "$p" 2>/dev/null) || ptype=""
                [ -n "$ptype" ] || continue
                mpt="/tmp/osa-hostdisk/$(basename "$p")"; mkdir -p "$mpt"
                if [ -n "$ro" ]; then
                    mount -o ro,nosuid,nodev "$p" "$mpt" 2>/dev/null || true
                else
                    mount -o rw,nosuid,nodev,uid=$U,gid=$G "$p" "$mpt" 2>/dev/null \
                        || mount -o rw,nosuid,nodev "$p" "$mpt" 2>/dev/null \
                        || mount -o ro,nosuid,nodev "$p" "$mpt" 2>/dev/null || true
                fi
            done
            out="$out${out:+,}$LOOP$tags"
        done
        export KVM_HOST_DISKS="$out"
    }
    osa_cleanup_host_disks() {
        for m in /tmp/osa-hostdisk/*; do [ -d "$m" ] && umount "$m" 2>/dev/null && rmdir "$m" 2>/dev/null; done
        for l in $OSA_LOOPS; do losetup -d "$l" 2>/dev/null; done
    }
    trap osa_cleanup_host_disks EXIT
    osa_setup_host_disks

    # The DRM VMM stays root (below), so what it creates in the run folder — a machine
    # New Machine makes in an install folder, SETUP.INI / CMOS.BIN, snapshots, captures,
    # manager/hosts/*.ini — would be root's, and the next `make new` (as you) could not
    # reset the folder (rm: permission denied, 11-19).  On the way out, hand every
    # root-owned file in the run folder (and a disk pool handed in from outside it) back
    # to the invoking user.  Only root-owned ones: nothing else changes owner.
    osa_give_back() {
        [ "$U" != 0 ] || return 0
        for d in "$MACHINE" "${OSA_POOL:-}"; do
            [ -n "$d" ] && [ -d "$d" ] && find "$d" -user 0 -exec chown -h "$U:$G" {} + 2>/dev/null
        done
        return 0
    }

    # Run the VMM (as a CHILD, not exec — so the loop cleanup above runs on exit;
    # the private namespace still tears the mounts down when this script exits).
    #   *-drm : needs root for /dev/dri (DRM master) + /dev/input — stay root.
    #   else  : SDL/X — drop back to the invoking user so X auth works; the
    #           pre-mount above already gave it browsable host disks.
    rc=0
    case "$VMM" in
        *-drm) trap 'osa_give_back; osa_cleanup_host_disks' EXIT
               "$VMM" "$@" || rc=$? ;;
        *)     if [ "$U" != 0 ]; then
                   # §rt-across-drop — 타이밍 스레드의 SCHED_FIFO(DESIGN-GUEST-
                   # TIMER §1.2 «스케줄 선언»)는 CAP_SYS_NICE 또는 RLIMIT_RTPRIO 로 허가된다.
                   # setpriv 로 uid 를 떨어뜨리면 capability 는 사라지고 rlimit 만
                   # 남는데, root 의 기본 RLIMIT_RTPRIO 는 0 이다.  그대로 두면
                   # `make new` 만 SCHED_FIFO 가 거부되어 타이머 지각이 25~30배인
                   # 축이 된다(qrun/usb 는 PID 1=root, new-drm 은 root 유지, prun 은
                   # limits.d 로 이미 받는다 — new 만 구멍이었다).
                   # ★prlimit 이 setpriv «앞» 이어야 한다: 한도 상향은 아직 root 일
                   # 때만 되고, 올려 둔 한도는 exec 를 넘어 상속된다.
                   prlimit --rtprio=20 \
                       setpriv --reuid="$U" --regid="$G" --init-groups "$VMM" "$@" || rc=$?
               else
                   "$VMM" "$@" || rc=$?
               fi ;;
    esac
    exit $rc
fi

# ------------------------------------------------------------------ #
# NON-ROOT: no namespace, no host-disk pre-mounts (headless verification)       #
# ------------------------------------------------------------------ #
"$VMM" "$@"
exit $?
