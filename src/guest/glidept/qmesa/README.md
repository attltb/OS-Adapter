# qemu-3dfx Mesa GL host files (X2 Mesa GL PT)

`kjliew/qemu-3dfx` commit **4776869**, `qemu-1/hw/mesa/` — GPL-2.0-or-later (the files' own headers).
Copied as they are; every change is marked `OSA`:
- `qemu/osdep.h` · `qemu/atomic.h` → `qmesa_osdep.h`;
- `mesagl_pfn.h`: the context attestation block list (`ASSERT_ATTEST` — SHA-1 of guest debug-message text that
  makes the host refuse GL contexts) is a no-op — our fork refuses no guest program;
- `mesagl_impl.c`: the host GL library is `libOpenGL.so.0` (glvnd, no GLX) before `libGL.so.1` · the host option
  file is `$OSA_MESAGL_CFG` (none by default), not `mesagl.cfg` in the working folder.

Not here: `mesapt_mm.c` (the QEMU device) lives on, changed, as `../mesapt_exec.c`; the context backends
(`mglcntx_linux.c` GLX · `mglcntx_sdlgl.c` · `mglcntx_mingw.c`) are replaced by `../mesapt_cntx.c` (EGL pbuffer).
Protocol: docs/device/SPEC-GLIDE-PT.md §8.
