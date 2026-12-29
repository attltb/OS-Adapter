#ifndef CONFIG_MACHINE_ORDER_H
#define CONFIG_MACHINE_ORDER_H

/*
 * machine_order.h — §mach-order: the user's order of the machines (Manager: Shift+Up / Shift+Down).
 *
 * <install>/manager/MACHINES.LST = one machine name per line, top first.  A machine it does not name comes
 * after the named ones, by name; no file = all by name.  Read by the Manager (its list · machines.cfg:
 * ui/manager_create.c) and by the installer core (machines.cfg: install/osi_core.c) — one rule for both.
 */

#include <string.h>
#include <strings.h>

#define MACHINE_ORDER_FILE "manager/MACHINES.LST"
#define MACHINE_ORDER_NONE 0x7FFFFFFF

/* The line of `txt` (the file's text, NUL-terminated) that is `name`. */
static inline int machine_order_rank(const char *txt, const char *name)
{
    size_t nl = strlen(name);
    int i = 0;
    for (const char *l = txt; l && *l; i++) {
        size_t n = strcspn(l, "\r\n");
        if (n == nl && !memcmp(l, name, n)) return i;
        l = strchr(l, '\n');
        if (l) l++;
    }
    return MACHINE_ORDER_NONE;
}

static inline int machine_order_cmp(const char *txt, const char *a, const char *b)
{
    int ra = machine_order_rank(txt, a), rb = machine_order_rank(txt, b);
    if (ra != rb) return ra < rb ? -1 : 1;
    int c = strcasecmp(a, b);
    return c ? c : strcmp(a, b);
}

#endif
