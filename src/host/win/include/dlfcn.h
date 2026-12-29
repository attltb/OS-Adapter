/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
#pragma once
#define RTLD_LAZY 1
#define RTLD_NOW 2
#define RTLD_LOCAL 0
#define RTLD_GLOBAL 0x100
#define RTLD_DEFAULT ((void *)0)
void *osa_dlopen(const char *f, int fl);
void *osa_dlsym(void *h, const char *s);
int osa_dlclose(void *h);
const char *osa_dlerror(void);
#define dlopen(f, fl) osa_dlopen((f), (fl))
#define dlsym(h, s) osa_dlsym((h), (s))
#define dlclose(h) osa_dlclose(h)
#define dlerror() osa_dlerror()
