/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
#include <stddef.h>
typedef struct { size_t gl_pathc; char **gl_pathv; size_t gl_offs; } glob_t;
#define GLOB_NOMATCH 3
#define GLOB_NOSORT 4
#define glob(p, f, e, g) ((g)->gl_pathc = 0, (g)->gl_pathv = 0, GLOB_NOMATCH)
#define globfree(g) ((void)0)
