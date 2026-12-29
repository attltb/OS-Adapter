/* osi_posix_win.h — the few POSIX file calls osi_import.c · osa_install.c are written with, over Win32 (osi_posix_win.c).
 * Windows only.  Include it AFTER the system headers: it renames stat · open · opendir … to its own.
 *
 * Paths are UTF-8, «D:/OS Adapter/disks/x» (either slash).  Not the CRT's narrow calls: those take the system's code page (a
 * Korean folder name), and their stat has whole seconds — the pool images' history (.osaw) is judged by the 100 ns of NTFS. */
#ifndef OSI_POSIX_WIN_H
#define OSI_POSIX_WIN_H
#ifdef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

struct osi_stat { uint64_t st_size, st_blocks; unsigned st_mode; struct timespec st_mtim; };
#undef  stat
#undef  fstat
#undef  lstat
#define stat          osi_stat
#define lstat         osi_stat           /* (links are not followed: a reparse point is S_ISLNK) */
#define fstat         osi_fstat
int osi_stat(const char *path, struct osi_stat *st);
int osi_fstat(int fd, struct osi_stat *st);
#ifndef S_IFLNK
#define S_IFLNK 0xA000
#endif
#undef  S_ISLNK
#define S_ISLNK(m) (((m) & 0xF000) == S_IFLNK)

struct osi_dirent { char d_name[780]; };
typedef struct osi_dir osi_dir_t;
#define DIR           osi_dir_t
#define dirent        osi_dirent
#define opendir       osi_opendir
#define readdir       osi_readdir
#define rewinddir     osi_rewinddir
#define closedir      osi_closedir
osi_dir_t *osi_opendir(const char *path);
struct osi_dirent *osi_readdir(osi_dir_t *d);
void osi_rewinddir(osi_dir_t *d);
int  osi_closedir(osi_dir_t *d);

#undef  open
#undef  fopen
#undef  fsync
#undef  ftruncate
#undef  mkdir
#undef  rmdir
#undef  rename
#undef  unlink
#undef  access
#undef  lseek
#undef  off_t
#define off_t         int64_t
#define open          osi_open
#define fopen         osi_fopen
#define pread         osi_pread
#define pwrite        osi_pwrite
#define fsync         osi_fsync
#define ftruncate     osi_ftruncate
#define mkdir(p, m)   osi_mkdir(p)
#define rmdir         osi_rmdir
#define rename        osi_plat_rename
#define unlink        osi_unlink
#define access(p, m)  (osi_plat_exists(p) ? 0 : (errno = ENOENT, -1))
#define utimensat(at, p, ts, fl) osi_utimens((p), (ts))
#define strcasestr    osi_strcasestr
#define sync()        ((void)0)          /* (each file is flushed as it is written) */
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
int   osi_open(const char *path, int flags, ...);
int   osi_open_uncached(const char *path);       /* read from the disk, not from memory: 4096-aligned buffers and offsets */
FILE *osi_fopen(const char *path, const char *mode);
ssize_t osi_pread(int fd, void *b, size_t n, int64_t at);
ssize_t osi_pwrite(int fd, const void *b, size_t n, int64_t at);
int   osi_fsync(int fd);
int   osi_ftruncate(int fd, int64_t n);
int   osi_mkdir(const char *path);
int   osi_rmdir(const char *path);
int   osi_unlink(const char *path);
int   osi_utimens(const char *path, const struct timespec ts[2]);
char *osi_strcasestr(const char *h, const char *n);

/* holes are not looked for: every byte is read and written (a target here is NTFS · exFAT · FAT — «dense», as on Linux) */
#define SEEK_DATA 3
#define lseek(fd, at, how) ((off_t)(at))
#define posix_fadvise(fd, a, n, what) ((void)0)
#define sync_file_range(fd, a, n, what) ((void)0)

struct osi_statvfs { uint64_t f_bavail, f_frsize; };
struct osi_statfs  { uint64_t f_type; };         /* the number Linux gives that filesystem */
#define statvfs       osi_statvfs
#define statfs        osi_statfs
int osi_statvfs(const char *path, struct osi_statvfs *v);   /* (path need not exist: its volume) */
int osi_statfs(const char *path, struct osi_statfs *f);
/* §win-sparse — NTFS: a file has holes only once it is marked so; before that a write past its end fills everything up to it. */
int  osi_win_holes(const char *path);            /* can files on that volume have holes? */
void osi_win_sparse(int fd);                     /* mark this one (a volume without them: nothing) */

/* the partition a path's volume is, as a reference names it: a GPT id (36) · «SSSSSSSS-NN» (MBR signature, number) · "" */
int osi_win_partuuid(const char *path, char *out, size_t cap);
#endif
#endif
