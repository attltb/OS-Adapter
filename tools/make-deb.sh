#!/usr/bin/env bash
# tools/make-deb.sh — the Linux package (docs/platform/DESIGN-INSTALL-LAYOUT.md §리눅스 배포 · 2 단계).
#
#   tools/make-deb.sh [--version V]        → build/os-adapter_<V>_amd64.deb   (needs build/payload: make install-payload)
#     --payload DIR · --tool osa-install · --setup osa-setup · --out FILE · --manager VMM (§remote)    what goes in (default: this tree's build/) —
#                                           tools/make-release.sh passes the release's SIGNED payload
#
# memtest86+'s shape: the files + an /etc/grub.d script + update-grub in the maintainer scripts.
#   /usr/bin/osa-install                  the installer core's command line (src/install)
#   /usr/share/os-adapter/payload/        an install folder's boot/ + the boot USB's GRUB (make install-payload)
#   /etc/grub.d/30_os-adapter             emits the install folder's loader.cfg — does nothing until
#                                         /etc/default/os-adapter names a folder (osa-install grub-linux)
#   /usr/bin/os-adapter-manager · /usr/lib/os-adapter/osa-vmm · its menu entry
#                                         the Manager on this desktop (§remote) — only with --manager <VMM>
# The package asks nothing (Debian practice): choosing the volume and folder is the wizard's (later:
# GTK4 «OS Adapter Setup» · now: osa-install create + grub-linux).  postinst renews the GRUB menu of an existing
# install folder's boot/ — that is how an update reaches it; postrm takes the GRUB entries away and
# leaves the install folder (machines · disks) alone.
set -euo pipefail
cd "$(dirname "$0")/.."
VER=$(tools/osa-version.sh)-1     # src/ui/version.h — the one place
TREE=""            # --tree DIR: only the installed file tree (the RPM packs it — installer/linux/os-adapter.spec)
PAYLOAD=build/payload TOOL=build/osa-install SETUP=build/setup-gtk/osa-setup OUTF="" MANAGER=""
while [ $# -gt 0 ]; do
    case "$1" in
    --version) VER=$2; shift 2 ;; --tree) TREE=$2; shift 2 ;;
    --payload) PAYLOAD=$2; shift 2 ;; --tool) TOOL=$2; shift 2 ;; --setup) SETUP=$2; shift 2 ;; --out) OUTF=$2; shift 2 ;;
    --manager) MANAGER=$2; shift 2 ;;
    *) echo "make-deb: unknown $1" >&2; exit 2 ;;
    esac
done

[ -f "$PAYLOAD/bzImage" ] && [ -f "$PAYLOAD/EFI/BOOTX64.EFI" ] && [ -x "$TOOL" ] ||
    { echo "make-deb: need $PAYLOAD (make install-payload) and $TOOL" >&2; exit 1; }
# a release's payload is signed with the project key (tools/make-release.sh); a development build's is not — such a
# package installs, but Secure Boot refuses it (osa-install says so)
if command -v sbverify >/dev/null && ! sbverify --cert keys/project-sb.pem "$PAYLOAD/bzImage" >/dev/null 2>&1; then
    echo "[deb] ★$PAYLOAD is NOT signed with the project key — a development package (Secure Boot: refused)"
fi

R=build/deb-root
rm -rf -- build/deb-root
mkdir -p "$R/DEBIAN" "$R/usr/bin" "$R/usr/share/os-adapter" "$R/etc/grub.d" "$R/usr/share/doc/os-adapter" \
         "$R/usr/share/polkit-1/actions"
install -m 0755 "$TOOL" "$R/usr/bin/osa-install"
cp -a "$PAYLOAD" "$R/usr/share/os-adapter/payload"
"$TOOL" grubd-script > "$R/etc/grub.d/30_os-adapter"
chmod 0755 "$R/etc/grub.d/30_os-adapter"
# polkit (the wizard runs as the user; «pkexec osa-install …» asks for an administrator once) ·
# the README · the wizard + its menu entry + Korean when built (tools/setup-gtk-vm-test.sh).
install -m 0644 tools/pkg/org.os-adapter.install.policy "$R/usr/share/polkit-1/actions/"
# §boot-names — the root service behind the desktop Manager (the machine names in this Linux's GRUB menu); on by the link
install -D -m 0644 -t "$R/usr/lib/systemd/system" tools/pkg/os-adapter-boot.socket tools/pkg/os-adapter-boot.service
install -d -m 0755 "$R/usr/lib/systemd/system/sockets.target.wants"
ln -s ../os-adapter-boot.socket "$R/usr/lib/systemd/system/sockets.target.wants/os-adapter-boot.socket"
install -m 0644 tools/pkg/README "$R/usr/share/doc/os-adapter/README"
install -m 0644 LICENSE "$R/usr/share/doc/os-adapter/LICENSE"
( cd resources/icons && find hicolor -type f -exec install -D -m 0644 {} "$OLDPWD/$R/usr/share/icons/{}" \; )     # tools/make-icons.py
mkdir -p "$R/usr/share/locale/ko/LC_MESSAGES"
msgfmt -o "$R/usr/share/locale/ko/LC_MESSAGES/os-adapter.mo" po/ko.po
if [ -x "$SETUP" ]; then
    install -m 0755 "$SETUP" "$R/usr/bin/osa-setup"
    install -D -m 0644 tools/pkg/os-adapter-setup.desktop "$R/usr/share/applications/os-adapter-setup.desktop"
    # «OS Adapter Disks» (the image mount bundle) — built beside the wizard (tools/setup-gtk-vm-test.sh)
    DISKS="$(dirname "$SETUP")/osa-disks"
    if [ -x "$DISKS" ]; then
        install -m 0755 "$DISKS" "$R/usr/bin/osa-disks"
        install -m 0644 tools/pkg/os-adapter-disks.desktop "$R/usr/share/applications/os-adapter-disks.desktop"
    else
        echo "[deb] ★no $DISKS — the package has no «OS Adapter Disks» (tools/setup-gtk-vm-test.sh builds it)"
    fi
    GTK_REC=", libgtk-4-1"
else
    GTK_REC=""
    echo "[deb] (no $SETUP — command line only)"
fi

# §remote — the Manager on this desktop: the VMM built for the host (SDL window) + its launcher
MGR_DEP="" MGR_REC=""
if [ -n "$MANAGER" ]; then
    [ -x "$MANAGER" ] || { echo "make-deb: --manager $MANAGER is not an executable" >&2; exit 1; }
    install -D -m 0755 "$MANAGER" "$R/usr/lib/os-adapter/osa-vmm"
    install -m 0755 tools/pkg/os-adapter-manager "$R/usr/bin/os-adapter-manager"
    install -D -m 0644 tools/pkg/os-adapter-manager.desktop "$R/usr/share/applications/os-adapter-manager.desktop"
    MGR_DEP=", libsdl2-2.0-0, libegl1, libgles2, libasound2t64 | libasound2, libslirp0, libfreetype6, zlib1g, libblkid1, libglib2.0-0t64 | libglib2.0-0"
    # the window's title bar on a GNOME Wayland desktop without X: libdecor's GTK plugin refuses any thread but the
    # program's first, and ours opens its window on another — the cairo one does not mind (2026-12-19)
    MGR_REC=", libdecor-0-plugin-1-cairo"
else
    echo "[deb] (no --manager — the package has no desktop Manager)"
fi

if [ -n "$TREE" ]; then
    rm -rf -- "$TREE"; mkdir -p "$TREE"; cp -a "$R/." "$TREE/"; rm -rf -- "$TREE/DEBIAN" build/deb-root
    echo "[deb] file tree -> $TREE"; exit 0
fi
SIZE_KB=$(du -sk "$R" | cut -f1)
cat > "$R/DEBIAN/control" <<EOF
Package: os-adapter
Version: $VER
Architecture: amd64
Maintainer: OS Adapter Project <noreply@os-adapter.invalid>
Installed-Size: $SIZE_KB
Depends: libc6, util-linux, efibootmgr${MGR_DEP}
Recommends: grub2-common | grub-common, dosfstools, exfatprogs, sbsigntool, mokutil, udisks2${GTK_REC}${MGR_REC}
Section: otheros
Priority: optional
Description: run operating systems that predate UEFI on this computer
 OS Adapter boots, from the boot menu, a small appliance that emulates a whole
 PC of the 1990s (BIOS, VGA, Sound Blaster, IDE ...) and runs DOS, Windows 3.x
 and Windows 95/98 on it.  This package adds its boot entry and the tool that
 sets up an install folder or a boot USB.
EOF
echo "/etc/grub.d/30_os-adapter" > "$R/DEBIAN/conffiles"

cat > "$R/DEBIAN/postinst" <<'EOF'
#!/bin/sh
# OS Adapter — the package is the BUNDLE (these tools · the wizard · the payload a NEW install copies ·
# the GRUB script).  An install folder updates ITSELF (DESIGN-SELF-UPDATE.md) — an upgrade never touches
# its boot/; it only renews the boot side: our GRUB on the EFI system partition · this system's GRUB menu if chosen.
set -e
[ "$1" = configure ] || exit 0
if [ -d /run/systemd/system ]; then              # §boot-names — listening from now on, not from the next start
    systemctl daemon-reload || :
    systemctl restart os-adapter-boot.socket || :
fi
OSA_INSTALL_DIR=
[ -r /etc/default/os-adapter ] && . /etc/default/os-adapter
if [ -n "$OSA_INSTALL_DIR" ] && [ -r "$OSA_INSTALL_DIR/OSADAPTER.INI" ]; then
    osa-install grub-linux --dest "$OSA_INSTALL_DIR" ||
        echo "OS Adapter: WARNING — the boot menu was not updated" >&2
else
    echo "OS Adapter is installed.  To set it up (see /usr/share/doc/os-adapter/README):"
    echo "    sudo osa-install install --payload /usr/share/os-adapter/payload --dest /var/lib/os-adapter"
fi
exit 0
EOF
cat > "$R/DEBIAN/prerm" <<'EOF'
#!/bin/sh
# OS Adapter — our GRUB on the ESP and its firmware entry go (§own-grub), while osa-install is still here.
set -e
case "$1" in
remove)
    [ ! -d /run/systemd/system ] || systemctl stop os-adapter-boot.socket || :
    osa-install grub-mark-remove || :
    ;;
esac
exit 0
EOF
cat > "$R/DEBIAN/postrm" <<'EOF'
#!/bin/sh
# OS Adapter — the GRUB entries go with the package; the install folder (machines, disk images)
# is the user's and stays.
set -e
case "$1" in
remove|purge)
    OSA_INSTALL_DIR=
    [ -r /etc/default/os-adapter ] && . /etc/default/os-adapter
    [ "$1" = purge ] && rm -f /etc/default/os-adapter
    rm -f /etc/udev/rules.d/70-os-adapter-usb.rules && udevadm control --reload 2>/dev/null || :       # §usb-allow
    [ ! -d /run/systemd/system ] || systemctl daemon-reload || :
    if command -v update-grub >/dev/null 2>&1; then update-grub || true
    elif command -v grub2-mkconfig >/dev/null 2>&1; then grub2-mkconfig -o /boot/grub2/grub.cfg || true
    elif command -v grub-mkconfig >/dev/null 2>&1; then grub-mkconfig -o /boot/grub/grub.cfg || true
    fi
    [ "$1" = remove ] && [ -n "$OSA_INSTALL_DIR" ] &&
        echo "OS Adapter: the install folder $OSA_INSTALL_DIR (machines, disk images) was left in place."
    ;;
esac
exit 0
EOF
chmod 0755 "$R/DEBIAN/postinst" "$R/DEBIAN/prerm" "$R/DEBIAN/postrm"
OUT=${OUTF:-build/os-adapter_${VER}_amd64.deb}
dpkg-deb --root-owner-group -Zxz --build "$R" "$OUT" >/dev/null
rm -rf -- build/deb-root
echo "[deb] $OUT ($(du -h "$OUT" | cut -f1))"
