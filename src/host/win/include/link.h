/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
struct dl_phdr_info { unsigned long dlpi_addr; const char *dlpi_name; const void *dlpi_phdr; unsigned short dlpi_phnum; };
#define dl_iterate_phdr(cb, d) 0
