# qemu-3dfx host files (X2 G3)

`kjliew/qemu-3dfx` commit **4776869**, `qemu-0/hw/3dfx/` — GPL-2.0-or-later (the files' own headers).
Copied as they are; every change is marked `OSA` (today: `qemu/osdep.h` → `q3dfx_osdep.h`).
`glidept_mm.c` (the QEMU device) is not here: its executor lives on, changed, as `../glidept_exec.c`;
`glidewnd.c` (QEMU's window glue) is replaced by `../glidept_wnd.c`.
Protocol: docs/device/SPEC-GLIDE-PT.md.
