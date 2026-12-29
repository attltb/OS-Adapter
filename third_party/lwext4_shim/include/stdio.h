/*
 * Minimal <stdio.h> shim for lwext4.  Debug printing is gated off
 * (-DCONFIG_DEBUG_PRINTF=0), so printf/snprintf are stubs.  Only
 * needed for the bare include directive lwext4 sources have.
 */

#ifndef LWEXT4_SHIM_STDIO_H
#define LWEXT4_SHIM_STDIO_H

#include <stddef.h>
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef NULL
#define NULL ((void *)0)
#endif

/* Opaque FILE — never used by lwext4 with debug off. */
typedef struct FILE FILE;
extern FILE *stdout;
extern FILE *stderr;

int printf  (const char *fmt, ...);
int fprintf (FILE *stream, const char *fmt, ...);
int snprintf(char *buf, size_t n, const char *fmt, ...);
int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap);

#ifdef __cplusplus
}
#endif

#endif /* LWEXT4_SHIM_STDIO_H */
