/* tools/win-hostinc/osa-host.h — forced into SeaBIOS's kconfig host tool (`conf`) when it is built as a Windows program
 * (tools/win-vmm-build.sh · HOSTCFLAGS).  POSIX bits mingw lacks: two-argument mkdir · LF files · rename over a file. */
#pragma once
#include <sys/stat.h>
#include <io.h>
#include <direct.h>
#define mkdir(path, mode) _mkdir(path)
/* files in binary mode: kconfig rewrites the committed .config* — in text mode they came out CRLF (whole-file git diffs) */
#include <fcntl.h>
#include <stdlib.h>
static void __attribute__((constructor)) osa_host_binmode(void) { _fmode = _O_BINARY; }
/* rename over an existing file (POSIX) — Windows' fails, so a second kconfig run could not update out/autoconf.h */
#include <stdio.h>
#include <windows.h>
static inline int osa_host_rename(const char *from, const char *to)
{ return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1; }
#define rename(from, to) osa_host_rename(from, to)
