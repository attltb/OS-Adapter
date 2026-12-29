/* tools/win-hostinc/regex.h — stub for SeaBIOS's kconfig on Windows (mingw has no POSIX regex).  kconfig uses it only for
 * menuconfig's symbol search (symbol.c sym_re_search); the build runs `conf --silentoldconfig`, which never calls it.
 * regcomp fails, so a search would find nothing rather than misbehave. */
#pragma once
#include <stddef.h>
typedef struct { int unused; } regex_t;
typedef int regoff_t;
typedef struct { regoff_t rm_so, rm_eo; } regmatch_t;
#define REG_EXTENDED 1
#define REG_ICASE    2
#define REG_NOMATCH  1
static inline int  regcomp(regex_t *r, const char *p, int f) { (void)r; (void)p; (void)f; return 1; }
static inline int  regexec(const regex_t *r, const char *s, size_t n, regmatch_t *m, int f)
{ (void)r; (void)s; (void)n; (void)m; (void)f; return REG_NOMATCH; }
static inline void regfree(regex_t *r) { (void)r; }
