# Disks for the guest

Put these into a machine's drive (Setup ▶ Devices, or the media hotkey).  OS Adapter runs without them.

| File | For | What it does |
|---|---|---|
| `osa-win9xfix.img` | Windows 95 · 98 · Me on the Host CPU or Hybrid engine | A floppy that starts by itself and fixes two bugs of Windows on fast processors.  Press a key, wait for DONE, take it out, restart. |
| `osa-bochsvbe.iso` | Windows 2000 · XP with the Bochs display card | The display driver: high resolutions, and a second monitor. |
| `osa-glidept.iso` | Windows 9x · 2000 · XP · DOS with 3D pass-through | Glide, OpenGL and Direct3D drawn by your graphics card. |

## Licenses and source

| File | Contains | License | Source |
|---|---|---|---|
| `osa-win9xfix.img` | patcher9x 0.9.91 (JHRobotics) | MIT | <https://github.com/JHRobotics/patcher9x> |
| | FreeDOS 1.4 kernel 2043 · FreeCOM 0.86a | GPL-2.0 | `freedos-1.4-kernel.zip` · `freedos-1.4-freecom.zip` (`SOURCE/`) |
| | CWSDPMI r7 (Charles W Sandmann) | free to redistribute | <http://sandmann.dotster.com/cwsdpmi/> |
| `osa-bochsvbe.iso` | our driver · ReactOS frame buffer driver | GPL-2.0 | `osa-guest-disks-source.tar.gz` |
| `osa-glidept.iso` | our driver · qemu-3dfx wrappers (KJ Liew) | GPL-2.0 | `osa-guest-disks-source.tar.gz` |
| | Wine9x (Wine authors · Jaroslav Hensl) | LGPL-2.1-or-later | `osa-guest-disks-source.tar.gz` |

They hold no Windows files and no files of 3dfx.  No warranty.
