/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
struct statvfs { unsigned long f_bsize, f_frsize; unsigned long long f_blocks, f_bfree, f_bavail, f_files, f_ffree, f_favail; unsigned long f_fsid, f_flag, f_namemax, f_type; };
#define ST_RDONLY 1
int osa_statvfs(const char *p, struct statvfs *s);
#define statvfs(p, s) osa_statvfs((p), (s))
#define fstatvfs(fd, s) (-1)
