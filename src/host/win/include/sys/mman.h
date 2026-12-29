/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
#include <stddef.h>
#include <sys/types.h>
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FIXED 0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON MAP_ANONYMOUS
#define MAP_NORESERVE 0x4000
#define MAP_POPULATE 0x8000
#define MAP_32BIT 0x40
#define MAP_HUGETLB 0x40000
#define MAP_FIXED_NOREPLACE 0x100000
#define MAP_FAILED ((void *)-1)
#define MADV_DONTNEED 4
#define MADV_HUGEPAGE 14
#define MADV_NOHUGEPAGE 15
#define MADV_WILLNEED 3
#define MADV_DONTFORK 10
#define MADV_REMOVE 9
#define MS_SYNC 4
#define MS_ASYNC 1
#define MFD_CLOEXEC 1
void *osa_mmap(void *a, size_t n, int prot, int fl, int fd, long long off);
int osa_munmap(void *a, size_t n);
int osa_mprotect(void *a, size_t n, int prot);
#define mmap(a, n, p, f, fd, o) osa_mmap((a), (n), (p), (f), (fd), (long long)(o))
#define munmap(a, n) osa_munmap((a), (n))
#define mprotect(a, n, p) osa_mprotect((a), (n), (p))
#define madvise(a, n, m) (0)
#define msync(a, n, f) (0)
#define mlock(a, n) (0)
#define memfd_create(n, f) (-1)
