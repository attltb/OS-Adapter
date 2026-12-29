#!/usr/bin/env bash
# tools/make-tarball.sh — the Linux tar bundle for distributions without a package of ours
# (DESIGN-INSTALL-LAYOUT.md §리눅스 배포: «그 밖의 배포판 = tar 묶음 (Ventoy 꼴)»).
#
#   tools/make-tarball.sh [--version V]   → build/os-adapter-<V>-linux-x86_64.tar.gz
#     --payload DIR · --tool osa-install · --setup osa-setup · --out FILE · --manager VMM   (as tools/make-deb.sh)
#
# Unpack anywhere, then:  sudo ./install.sh   (files under /usr/local · the polkit action · the GRUB
# script · a menu entry for «OS Adapter Setup») and run «OS Adapter Setup» — or the command line
# (README).  ./uninstall.sh takes it all away again and leaves the install folder (machines,
# disk images) alone, as the package does.
set -euo pipefail
cd "$(dirname "$0")/.."
VER=$(tools/osa-version.sh)       # src/ui/version.h — the one place
PAYLOAD=build/payload TOOL=build/osa-install SETUP=build/setup-gtk/osa-setup OUTF="" MANAGER=""
while [ $# -gt 0 ]; do
    case "$1" in
    --version) VER=$2; shift 2 ;;
    --payload) PAYLOAD=$2; shift 2 ;; --tool) TOOL=$2; shift 2 ;; --setup) SETUP=$2; shift 2 ;; --out) OUTF=$2; shift 2 ;;
    --manager) MANAGER=$2; shift 2 ;;
    *) echo "make-tarball: unknown $1" >&2; exit 2 ;;
    esac
done
[ -f "$PAYLOAD/bzImage" ] && [ -x "$TOOL" ] ||
    { echo "make-tarball: need $PAYLOAD (make install-payload) and $TOOL" >&2; exit 1; }
# a release's payload is signed with the project key (tools/make-release.sh); a development build's is not — such a
# package installs, but Secure Boot refuses it (osa-install says so)
if command -v sbverify >/dev/null && ! sbverify --cert keys/project-sb.pem "$PAYLOAD/bzImage" >/dev/null 2>&1; then
    echo "[tarball] ★$PAYLOAD is NOT signed with the project key — a development package (Secure Boot: refused)"
fi

N=os-adapter-$VER
T=build/tarball
rm -rf -- build/tarball
mkdir -p "$T/$N/bin" "$T/$N/share/locale/ko/LC_MESSAGES"
install -m 0755 "$TOOL" "$T/$N/bin/osa-install"
[ -x "$(dirname "$SETUP")/osa-disks" ] && install -m 0755 "$(dirname "$SETUP")/osa-disks" "$T/$N/bin/osa-disks"
[ -x "$SETUP" ] && install -m 0755 "$SETUP" "$T/$N/bin/osa-setup" ||
    echo "[tarball] (no $SETUP — command line only; tools/setup-gtk-vm-test.sh builds it)"
msgfmt -o "$T/$N/share/locale/ko/LC_MESSAGES/os-adapter.mo" po/ko.po
if [ -n "$MANAGER" ]; then                       # §remote — the desktop Manager (as tools/make-deb.sh --manager)
    install -m 0755 "$MANAGER" "$T/$N/bin/osa-vmm"
    install -m 0755 tools/pkg/os-adapter-manager "$T/$N/bin/os-adapter-manager"
    cp tools/pkg/os-adapter-manager.desktop "$T/$N/share/"
fi
cp -a "$PAYLOAD" "$T/$N/payload"
"$TOOL" grubd-script > "$T/$N/30_os-adapter"

cat > "$T/$N/install.sh" <<'EOF'
#!/bin/sh
# OS Adapter — install the tools from this bundle (as root).  The install folder is made by
# «OS Adapter Setup» (or osa-install create) afterwards.
set -e
[ "$(id -u)" = 0 ] || { echo "run as root: sudo ./install.sh" >&2; exit 1; }
cd "$(dirname "$0")"
P=/usr/local
install -d $P/bin $P/share/os-adapter /usr/share/polkit-1/actions $P/share/applications $P/share/locale/ko/LC_MESSAGES
install -m 0755 bin/osa-install $P/bin/osa-install
[ -x bin/osa-setup ] && install -m 0755 bin/osa-setup $P/bin/osa-setup
rm -rf $P/share/os-adapter/payload && cp -a payload $P/share/os-adapter/payload
install -m 0644 LICENSE $P/share/os-adapter/LICENSE
install -m 0644 share/locale/ko/LC_MESSAGES/os-adapter.mo $P/share/locale/ko/LC_MESSAGES/
( cd share && find hicolor -type f -exec install -D -m 0644 {} $P/share/icons/{} \; )
install -m 0755 30_os-adapter /etc/grub.d/30_os-adapter
sed 's#/usr/bin/osa-install#/usr/local/bin/osa-install#' share/org.os-adapter.install.policy > /usr/share/polkit-1/actions/org.os-adapter.install.policy
[ -x bin/osa-setup ] && install -m 0644 share/os-adapter-setup.desktop $P/share/applications/
[ -x bin/osa-disks ] && install -m 0755 bin/osa-disks $P/bin/osa-disks && install -m 0644 share/os-adapter-disks.desktop $P/share/applications/
if [ -x bin/osa-vmm ]; then                      # the desktop Manager (os-adapter-manager finds /usr/local/lib/…)
    install -d $P/lib/os-adapter
    install -m 0755 bin/osa-vmm $P/lib/os-adapter/osa-vmm
    install -m 0755 bin/os-adapter-manager $P/bin/os-adapter-manager
    install -m 0644 share/os-adapter-manager.desktop $P/share/applications/
fi
if [ -d /etc/systemd/system ] && command -v systemctl >/dev/null 2>&1; then   # §boot-names — the desktop Manager's changes in this Linux's GRUB menu
    install -m 0644 share/os-adapter-boot.socket /etc/systemd/system/
    sed 's#/usr/bin/osa-install#/usr/local/bin/osa-install#' share/os-adapter-boot.service > /etc/systemd/system/os-adapter-boot.service
    systemctl enable os-adapter-boot.socket || :
    if [ -d /run/systemd/system ]; then systemctl daemon-reload || :; systemctl restart os-adapter-boot.socket || :; fi
fi
# an install folder from before updates ITSELF (DESIGN-SELF-UPDATE.md): only the GRUB menu is renewed
OSA_INSTALL_DIR=
[ -r /etc/default/os-adapter ] && . /etc/default/os-adapter
if [ -n "$OSA_INSTALL_DIR" ] && [ -r "$OSA_INSTALL_DIR/OSADAPTER.INI" ]; then
    $P/bin/osa-install grub-linux --dest "$OSA_INSTALL_DIR"
    echo "OS Adapter tools updated (the install folder $OSA_INSTALL_DIR updates itself)"
else
    echo "OS Adapter tools installed.  Run «Installer (OS Adapter)» (osa-setup) to install it on this computer or make a boot USB."
fi
EOF
cat > "$T/$N/uninstall.sh" <<'EOF'
#!/bin/sh
# OS Adapter — remove what install.sh put in place.  The install folder (machines, disk images) stays.
set -e
[ "$(id -u)" = 0 ] || { echo "run as root: sudo ./uninstall.sh" >&2; exit 1; }
P=/usr/local
OSA_INSTALL_DIR=
[ -r /etc/default/os-adapter ] && . /etc/default/os-adapter
if [ -e /etc/systemd/system/os-adapter-boot.socket ]; then
    systemctl disable --now os-adapter-boot.socket || :
    rm -f /etc/systemd/system/os-adapter-boot.socket /etc/systemd/system/os-adapter-boot.service
    [ ! -d /run/systemd/system ] || systemctl daemon-reload || :
fi
$P/bin/osa-install grub-mark-remove || :          # our GRUB on the ESP · its firmware entry (§own-grub)
rm -f $P/bin/osa-install $P/bin/osa-setup /etc/grub.d/30_os-adapter /etc/default/os-adapter \
      /usr/share/polkit-1/actions/org.os-adapter.install.policy $P/share/applications/os-adapter-setup.desktop \
      $P/share/locale/ko/LC_MESSAGES/os-adapter.mo \
      $P/bin/os-adapter-manager $P/share/applications/os-adapter-manager.desktop \
      $P/bin/osa-disks $P/share/applications/os-adapter-disks.desktop
rm -rf $P/share/os-adapter $P/lib/os-adapter
rm -f $P/share/icons/hicolor/*/apps/os-adapter-setup.* $P/share/icons/hicolor/*/apps/os-adapter-disks.* $P/share/icons/hicolor/*/apps/os-adapter-manager.*
rm -f /etc/udev/rules.d/70-os-adapter-usb.rules && udevadm control --reload 2>/dev/null || :       # §usb-allow
if command -v update-grub >/dev/null 2>&1; then update-grub
elif command -v grub2-mkconfig >/dev/null 2>&1; then grub2-mkconfig -o /boot/grub2/grub.cfg
elif command -v grub-mkconfig >/dev/null 2>&1; then grub-mkconfig -o /boot/grub/grub.cfg
fi
[ -n "$OSA_INSTALL_DIR" ] && echo "OS Adapter: the install folder $OSA_INSTALL_DIR (machines, disk images) was left in place."
exit 0
EOF
chmod 0755 "$T/$N/install.sh" "$T/$N/uninstall.sh" "$T/$N/30_os-adapter"
cp tools/pkg/org.os-adapter.install.policy tools/pkg/os-adapter-setup.desktop tools/pkg/os-adapter-disks.desktop \
   tools/pkg/os-adapter-boot.socket tools/pkg/os-adapter-boot.service "$T/$N/share/"
cp -r resources/icons/hicolor "$T/$N/share/hicolor"          # the icons (tools/make-icons.py)
cp tools/pkg/README "$T/$N/README"
cp LICENSE "$T/$N/LICENSE"
OUT=${OUTF:-build/$N-linux-x86_64.tar.gz}
tar -C "$T" --owner=root:0 --group=root:0 -czf "$OUT" "$N"
rm -rf -- build/tarball
echo "[tarball] $OUT ($(du -h "$OUT" | cut -f1))"
