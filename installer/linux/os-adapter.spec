# installer/linux/os-adapter.spec — the RPM (Fedora · openSUSE family) · DESIGN-INSTALL-LAYOUT.md §리눅스 배포.
# The same files and the same maintainer-script behaviour as tools/make-deb.sh.  Packs the file tree that
# «tools/make-deb.sh --tree» writes (_sourcedir/stage); rpmbuild runs on Fedora (tools/rpm-vm-test.sh).
# --with manager: the desktop Manager is in the tree (tools/make-deb.sh --tree … --manager)
%bcond_with manager
# the header names the build host — not this computer's (tools/ship-names.py)
%global _buildhost os-adapter
Name:           os-adapter
Version:        0.8.2
# ↑ replaced from src/ui/version.h when built (tools/rpm-vm-test.sh)
Release:        1
Summary:        Run operating systems that predate UEFI on this computer
License:        GPL-2.0-or-later AND LGPL-2.1-or-later AND MIT
URL:            https://github.com/attltb/OS-Adapter
BuildArch:      x86_64
Requires:       util-linux, grub2-tools, efibootmgr
Recommends:     dosfstools, exfatprogs, sbsigntools, mokutil, gtk4, udisks2
%if %{with manager}
Requires:       SDL2, libglvnd-egl, libglvnd-gles, alsa-lib, libslirp, freetype, zlib, libblkid, glib2
%endif
AutoReqProv:    no

%description
OS Adapter boots, from the boot menu, a small appliance that emulates a whole
PC of the 1990s (BIOS, VGA, Sound Blaster, IDE ...) and runs DOS, Windows 3.x
and Windows 95/98 on it.  This package adds its boot entry and the tools that
set up an install folder or a boot USB.

%install
cp -a %{_sourcedir}/stage/. %{buildroot}/

%files
/usr/bin/osa-install
/usr/bin/osa-setup
/usr/bin/osa-disks
/usr/share/applications/os-adapter-disks.desktop
/usr/share/os-adapter
%config(noreplace) /etc/grub.d/30_os-adapter
/usr/share/polkit-1/actions/org.os-adapter.install.policy
/usr/share/icons/hicolor/*/apps/os-adapter-*
/usr/share/applications/os-adapter-setup.desktop
/usr/lib/systemd/system/os-adapter-boot.socket
/usr/lib/systemd/system/os-adapter-boot.service
/usr/lib/systemd/system/sockets.target.wants/os-adapter-boot.socket
/usr/share/locale/ko/LC_MESSAGES/os-adapter.mo
%doc /usr/share/doc/os-adapter/README
%license /usr/share/doc/os-adapter/LICENSE
%if %{with manager}
/usr/bin/os-adapter-manager
/usr/lib/os-adapter
/usr/share/applications/os-adapter-manager.desktop
%endif

%post
if [ -d /run/systemd/system ]; then
    systemctl daemon-reload || :
    systemctl restart os-adapter-boot.socket || :
fi
# the package is the bundle: an install folder updates ITSELF (DESIGN-SELF-UPDATE.md) — only the GRUB
# menu is renewed here (the new script), never the folder's boot/
OSA_INSTALL_DIR=
[ -r /etc/default/os-adapter ] && . /etc/default/os-adapter
if [ -n "$OSA_INSTALL_DIR" ] && [ -r "$OSA_INSTALL_DIR/OSADAPTER.INI" ]; then
    osa-install grub-linux --dest "$OSA_INSTALL_DIR" || :
else
    echo "OS Adapter is installed.  Run «Installer (OS Adapter)» (osa-setup) to set it up — see /usr/share/doc/os-adapter/README."
fi
:

%preun
# erased: our GRUB on the ESP and its firmware entry go (§own-grub), while osa-install is still here
if [ "$1" = 0 ]; then
    [ ! -d /run/systemd/system ] || systemctl stop os-adapter-boot.socket || :
    osa-install grub-mark-remove || :
fi
:

%postun
# $1 = 0: erased (not an upgrade) — the GRUB entries go; the install folder (machines, disk images) stays
if [ "$1" = 0 ]; then
    OSA_INSTALL_DIR=
    [ -r /etc/default/os-adapter ] && . /etc/default/os-adapter
    rm -f /etc/default/os-adapter
    rm -f /etc/udev/rules.d/70-os-adapter-usb.rules && udevadm control --reload 2>/dev/null || :       # §usb-allow
    [ ! -d /run/systemd/system ] || systemctl daemon-reload || :
    grub2-mkconfig -o /boot/grub2/grub.cfg >/dev/null 2>&1 || :
    [ -n "$OSA_INSTALL_DIR" ] && echo "OS Adapter: the install folder $OSA_INSTALL_DIR (machines, disk images) was left in place."
fi
:
