/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
#define MS_RDONLY 1
#define MS_REMOUNT 32
#define MNT_DETACH 2
#define mount(s, t, f, fl, d) (-1)
#define umount(t) (-1)
#define umount2(t, f) (-1)
