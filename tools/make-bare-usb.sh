#!/bin/bash
#
# Make a bare-metal boot USB — the one a user gets.  This is the installer's
# «② Install on a removable drive» (`osa-install usb`, DESIGN-INSTALL-LAYOUT.md §② 부팅 USB) run on
# build/payload: the menu shown for 5 s, OS Adapter Manager in it, the whole stick used.
# Nothing here lays the stick out itself, so a test USB cannot drift from the real one.
#
#   tools/make-bare-usb.sh /dev/sdX [--seed DIR] [--kernel-args "..."]
#   (invoked by `make usb USB=/dev/sdX [USB_MACHINES="a.ini b.ini"]`)
#
#   --seed DIR      an install folder whose machines/ + disks/ are added afterwards (test
#                   machines; a user's stick starts with none).  They show in the menu like
#                   machines the Manager made.
#   --kernel-args   knobs (osaenv.NAME=VALUE) for the menu's entries
#
# DESTRUCTIVE: erases the WHOLE device.  osa-install refuses a partition, a disk that
# holds this computer's system and a non-removable disk (USB_ALLOW_FIXED=<dev> lets a
# known-spare fixed one through), and unmounts what the desktop mounted.  Here: retype
# the device name to confirm (USB_CONFIRM=<dev> = scripted).  Only the writing is sudo.
#
set -euo pipefail
cd "$(dirname "$0")/.."
DEV="" SEED="" KARGS=""
die() { echo "make usb: $*" >&2; exit 1; }
while [ $# -gt 0 ]; do
    case "$1" in
        --seed)        SEED="$2"; shift 2 ;;
        --kernel-args) KARGS="$2"; shift 2 ;;
        -*) die "unknown option $1" ;;
        *)  DEV="$1"; shift ;;
    esac
done
OSAI="$PWD/build/osa-install" PAY="$PWD/build/payload"
[ -n "$DEV" ] || die "no target device.  Usage: make usb USB=/dev/sdX [USB_MACHINES=\"a.ini …\"]"
[ -b "$DEV" ] || die "$DEV is not a block device"
[ -x "$OSAI" ] && [ -f "$PAY/EFI/BOOTX64.EFI" ] || die "no build/osa-install · build/payload (make install-payload)"
[ -z "$SEED" ] || [ -d "$SEED/machines" ] || die "--seed $SEED has no machines/"

echo "=================================================================="
echo "  MAKE AN OS Adapter BOOT USB  —  THIS ERASES THE WHOLE DEVICE"
echo "    device   : $DEV   ($(lsblk -dno MODEL,SIZE "$DEV" | tr -s ' '))"
echo "    version  : $(cat "$PAY/VERSION")"
echo "    machines : $([ -n "$SEED" ] && ls "$SEED/machines" | tr '\n' ' ' || echo "none (as a user's stick — make them in the Manager)")"
echo "=================================================================="
# From the terminal, not stdin: under `make` the recipe's stdin is not the terminal.
CONFIRM="${USB_CONFIRM:-}"
if [ -z "$CONFIRM" ]; then
    [ -e /dev/tty ] || die "no terminal for the confirmation prompt — set USB_CONFIRM=$DEV to bypass"
    read -r -p "  Retype the device path ($DEV) to confirm: " CONFIRM < /dev/tty
fi
[ "$CONFIRM" = "$DEV" ] || die "confirmation did not match — aborted (nothing written)"

sudo "$OSAI" usb --device "$DEV" --payload "$PAY" --yes ${USB_ALLOW_FIXED:+--allow-fixed "$USB_ALLOW_FIXED"}

if [ -n "$SEED" ] || [ -n "$KARGS" ]; then
    sudo udevadm settle
    P2=$(lsblk -nrpo NAME,PARTLABEL "$DEV" | awk '$2 ~ /^OS/ {print $1; exit}')
    [ -n "$P2" ] || die "the OS Adapter partition did not appear on $DEV"
    M=$(mktemp -d)
    trap 'sudo umount "$M" 2>/dev/null || true; rmdir "$M" 2>/dev/null || true' EXIT
    sudo mount -t exfat "$P2" "$M"
    if [ -n "$SEED" ]; then
        echo "[usb] adding the test machines ..."
        for d in machines disks; do [ ! -d "$SEED/$d" ] || sudo cp -r "$SEED/$d" "$M/"; done
    fi
    sudo "$OSAI" grub-cfg --dest "$M" --bare-metal ${KARGS:+--kernel-args "$KARGS"}
    sudo umount "$M"
fi
sync
echo
echo "Done.  Boot the target machine from $DEV (its firmware's boot menu — UEFI)."
