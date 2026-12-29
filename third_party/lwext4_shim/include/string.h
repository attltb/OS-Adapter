/*
 * Minimal <string.h> shim for lwext4 (and any other freestanding code
 * that needs it).  Functions are declared here and implemented in
 * third_party/lwext4_shim/lwext4_shim.c with external linkage.
 *
 * Set up so this header takes precedence over the iPXE shim
 * (src/driver/ipxe/include/string.h) for lwext4 translation units —
 * the per-target build rule passes -Ithird_party/lwext4_shim/include
 * before -Isrc/driver/ipxe/include.
 */

#ifndef LWEXT4_SHIM_STRING_H
#define LWEXT4_SHIM_STRING_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void   *memcpy (void *dest, const void *src, size_t n);
void   *memset (void *s,    int c,           size_t n);
void   *memmove(void *dest, const void *src, size_t n);
int     memcmp (const void *s1, const void *s2, size_t n);

size_t  strlen (const char *s);
int     strcmp (const char *s1, const char *s2);
int     strncmp(const char *s1, const char *s2, size_t n);
char   *strcpy (char *dest, const char *src);
char   *strncpy(char *dest, const char *src, size_t n);
char   *strchr (const char *s, int c);
char   *strrchr(const char *s, int c);
char   *strstr (const char *haystack, const char *needle);
char   *strerror(int errnum);
size_t  strnlen(const char *s, size_t maxlen);
char   *strcat (char *dest, const char *src);

#ifdef __cplusplus
}
#endif

#endif /* LWEXT4_SHIM_STRING_H */
