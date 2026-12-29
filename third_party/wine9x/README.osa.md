# wine9x (OS Adapter copy)

WineD3D 1.7.55 for Windows 9x — **JHRobotics/wine9x** commit `3fbe3fd` (2026-11-01), LGPL-2.1 (`LICENSE`).
Submodules copied in place: `pthread9x/` = JHRobotics/pthread9x `2a54bf4` · `nocrt/` = JHRobotics/nocrt `55b214c` (MIT-0).
No source changes.

Why it is here: the public release binaries (1.7.55.45) are built with SSE2 (WINED3D.DLL has ~10 000 xmm
instructions) and die with «invalid opcode» on the 90s machine's Pentium II.  `tools/guestdrv/glide-pt/build.sh` builds
it from this source with `config.mk-sample` as it is (`-march=pentium2` · no SSE) and puts the DLLs on the 3D
pass-through CD (`D3D\`) — Direct3D 1–9 on our OPENGL32.DLL (docs/device/SPEC-GLIDE-PT.md §8).
