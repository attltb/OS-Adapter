/* crt-p2.c — build-win.sh only: the four C library functions MSYS2's 32-bit gcc carries compiled with SSE2 (libmingwex: printf's
 * formatter · basename), on MSVCRT.DLL's own instead — the DLL has to run on a Pentium II.  Linked ahead of the library,
 * so its copies are never pulled in.  The formats the wrapper uses (%s %u %x %lu %08x …) are the same in both. */
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
typedef struct _iobuf osa_file;
__declspec(dllimport) int __cdecl _vsnprintf(char *, size_t, const char *, va_list);
__declspec(dllimport) int __cdecl vfprintf(osa_file *, const char *, va_list);

int __cdecl __mingw_vsnprintf(char *b, size_t n, const char *f, va_list ap)
{
    int r = _vsnprintf(b, n, f, ap);
    if (n && (r < 0 || (size_t)r >= n)) { b[n - 1] = 0; r = (int)n; }     /* MSVCRT leaves it unterminated */
    return r;
}
int __cdecl __mingw_sprintf(char *b, const char *f, ...)
{
    va_list ap; va_start(ap, f);
    int r = _vsnprintf(b, 0x7FFFFFFF, f, ap);
    va_end(ap); return r;
}
int __cdecl __mingw_fprintf(osa_file *s, const char *f, ...)
{
    va_list ap; va_start(ap, f);
    int r = vfprintf(s, f, ap);
    va_end(ap); return r;
}
char *__cdecl basename(char *p)
{
    char *a = strrchr(p, '\\'), *b = strrchr(p, '/');
    if (b > a) a = b;
    return a ? a + 1 : p;
}
