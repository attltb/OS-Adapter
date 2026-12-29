/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
#define EFD_NONBLOCK 1
#define EFD_CLOEXEC 2
#define EFD_SEMAPHORE 4
int osa_eventfd(unsigned v, int fl);
#define eventfd(v, f) osa_eventfd((v), (f))
