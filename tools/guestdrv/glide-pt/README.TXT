OS Adapter - 3D pass-through drivers (Glide, OpenGL, Direct3D)

For a machine with "Glide pass-through" as its 3D card.
  Windows 95 / 98 / Me   put this disc in; Windows finds the device and
                         asks for a driver - let it search this disc
  Windows 2000 / XP      run OSASETUP.EXE
  DOS Glide games        copy DOS\GLIDE2X.OVL over the game's own file
  OpenGL games           copy OPENGL\OPENGL32.DLL next to the game's EXE
  Direct3D games         see D3D\README.TXT

What is on this disc, and its licenses
  GLIDE.DLL GLIDE2X.DLL GLIDE3X.DLL DOS\GLIDE2X.OVL OPENGL\OPENGL32.DLL
      from qemu-3dfx, (c) KJ Liew, changed for OS Adapter
      GNU GPL version 2 or later (COPYING.TXT)
  OSAPT.SYS OSAPT.VXD OSAPT.INF OSASETUP.EXE
      OS Adapter, GNU GPL version 2 (COPYING.TXT)
      OSAPT.VXD uses vmm.h from vmdisp9x, (c) Jaroslav Hensl, MIT (MIT.TXT)
  D3D\*.DLL
      Wine9x, (c) the Wine project authors and Jaroslav Hensl
      GNU LGPL version 2.1 or later (D3D\LICENSE.TXT,
      D3D\LGPL.TXT); its threads library: D3D\PTHREAD.TXT
There is no warranty.

Source code: https://github.com/attltb/OS-Adapter
  tools/guestdrv/glide-pt and third_party/wine9x
  - and as an archive beside this disc on the page it came from
3dfx, Glide and Voodoo are names of their owners; this disc has none of
their files.
