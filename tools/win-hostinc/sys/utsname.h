/* tools/win-hostinc/sys/utsname.h — stub for SeaBIOS's kconfig on Windows: symbol.c reads uname().release only as the
 * default of the UNAME_RELEASE symbol, which SeaBIOS's Kconfig does not use. */
#pragma once
#include <string.h>
struct utsname { char sysname[65], nodename[65], release[65], version[65], machine[65]; };
static inline int uname(struct utsname *u)
{
    memset(u, 0, sizeof *u);
    strcpy(u->sysname, "Windows"); strcpy(u->release, "0"); strcpy(u->machine, "x86_64");
    return 0;
}
