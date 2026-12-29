# ReactOS generic frame-buffer display driver (framebuf)

Source: <https://github.com/reactos/reactos> `win32ss/drivers/displays/framebuf/` at commit
`22d8c0fd541eaf92b3462ae1d252cdbba16e30db` (2022-09-26) — enable.c · palette.c · pointer.c · screen.c · surface.c · framebuf.h,
unmodified but for §x1-dd (2026-12-15): enable.c's empty DrvEnableDirectDraw/DrvDisableDirectDraw give way to OS Adapter's
DirectDraw HAL (`tools/guestdrv/nt-bochs/ddraw.c` · + DrvGetDirectDrawInfo in the function table) · framebuf.h's PDEV gains three fields.  Author Filip Navara (2004) · GPL-2.0-or-later (each file's header).  The DirectDraw files (dd.c · ddenable.c) are
not taken — framebuf's CMakeLists builds without them too.

Used as `bochsdsp.dll`, the display DLL of OS Adapter's NT-family Bochs VBE driver (§X1 —
docs/device/DESIGN-PARAVIRT-DEVICES.md §1.7 · tools/guestdrv/nt-bochs/).  ★Not `framebuf_new` (NT 4 DDK sample licence — removed
from ReactOS in 2023).
