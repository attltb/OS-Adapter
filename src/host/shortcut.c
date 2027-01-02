/* host/shortcut.c — §shortcut on Linux: host/shortcut.h. */
#ifndef _WIN32
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "host/shortcut.h"

#define LAUNCHER "os-adapter-manager"

/* The install folder is left out when it is the one the launcher finds by itself (it says so): it also mounts that volume. */
static int own_install(void) { const char *o = getenv("OSA_INSTALL_OWN"); return o && *o == '1'; }

static int apps_dir(char *out, size_t cap)
{
    const char *d = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
    int n = d && *d == '/' ? snprintf(out, cap, "%s/applications", d) : h && *h ? snprintf(out, cap, "%s/.local/share/applications", h) : 0;
    return n > 0 && (size_t)n < cap;
}
/* one file per machine of an install folder, under a name that follows from the two: it is found again without a list */
static int entry_path(const char *install, const char *machine, char *out, size_t cap)
{
    char d[700];
    uint64_t f = 0xcbf29ce484222325ull;
    if (!apps_dir(d, sizeof d)) return 0;
    for (const char *p = install; *p; p++) f = (f ^ (uint8_t)*p) * 0x100000001b3ull;
    f = (f ^ '\n') * 0x100000001b3ull;
    for (const char *p = machine; *p; p++) f = (f ^ (uint8_t)*p) * 0x100000001b3ull;
    int n = snprintf(out, cap, "%s/os-adapter-machine-%016llx.desktop", d, (unsigned long long)f);
    return n > 0 && (size_t)n < cap;
}
static void mkdirs(char *p)
{
    for (char *s = p + 1; *s; s++) if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    mkdir(p, 0755);
}
static int on_path(const char *prog)
{
    const char *p = getenv("PATH");
    while (p && *p) {
        size_t n = strcspn(p, ":");
        char f[700];
        if (n && snprintf(f, sizeof f, "%.*s/%s", (int)n, p, prog) < (int)sizeof f && !access(f, X_OK)) return 1;
        p += n + (p[n] == ':');
    }
    return 0;
}
/* an argument of Exec= (Desktop Entry Specification «The Exec key»): quoted, then the escapes of a string value on top */
static void put_arg(FILE *f, const char *a)
{
    fputs(" \"", f);
    for (; *a; a++) {
        if (*a == '\\') fputs("\\\\\\\\", f);
        else if (*a == '"' || *a == '`' || *a == '$') fprintf(f, "\\\\%c", *a);
        else if (*a == '%') fputs("%%", f);
        else fputc(*a, f);
    }
    fputc('"', f);
}

int shortcut_make(const char *install, const char *machine, char *err, int cap)
{
    char p[800], t[820], d[700];
    if (!on_path(LAUNCHER)) { snprintf(err, (size_t)cap, "the os-adapter package is not installed here."); return 0; }
    if (strpbrk(install, "\r\n") || !apps_dir(d, sizeof d) || !entry_path(install, machine, p, sizeof p)) {
        snprintf(err, (size_t)cap, "there is no folder for it."); return 0;
    }
    mkdirs(d);
    snprintf(t, sizeof t, "%s.new", p);
    FILE *f = fopen(t, "w");
    if (!f) { snprintf(err, (size_t)cap, "%s.", strerror(errno)); return 0; }
    fprintf(f, "[Desktop Entry]\nType=Application\nName=%s\n"
               "Comment=Starts this OS Adapter machine\nComment[ko]=이 OS Adapter 머신을 켭니다\nExec=" LAUNCHER " --start", machine);
    put_arg(f, machine);
    if (!own_install()) put_arg(f, install);
    /* TryExec: not listed any more once OS Adapter is uninstalled */
    fputs("\nTryExec=" LAUNCHER "\nIcon=os-adapter-manager\nTerminal=false\nCategories=System;Emulator;\n", f);
    int bad = ferror(f);
    if (fclose(f) || bad || rename(t, p)) { snprintf(err, (size_t)cap, "%s.", strerror(errno)); unlink(t); return 0; }
    printf("[shortcut] '%s' → %s\n", machine, p);
    return 1;
}
void shortcut_drop(const char *install, const char *machine)
{
    char p[800];
    if (entry_path(install, machine, p, sizeof p) && !unlink(p)) printf("[shortcut] '%s' taken away\n", machine);
}
void shortcut_rename(const char *install, const char *from, const char *to)
{
    char p[800], e[120];
    if (!strcmp(from, to) || !entry_path(install, from, p, sizeof p) || access(p, F_OK)) return;
    if (shortcut_make(install, to, e, sizeof e)) unlink(p);
    else printf("[shortcut] ★'%s' still has its old name: %s\n", to, e);
}
#endif
