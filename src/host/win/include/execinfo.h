/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
#define backtrace(b, n) 0
#define backtrace_symbols_fd(b, n, fd) ((void)0)
#define backtrace_symbols(b, n) ((char **)0)
