#ifndef GUEST_CHIPSET_SIS471_H
#define GUEST_CHIPSET_SIS471_H

/* SiS 85C407/85C471 — the 486 Class board's core logic (sis471.c,
 * docs/device/DESIGN-486-CLASS.md §3).  Ports 22h/23h (index/data) · E1h/E2h.
 * Call after shadow_init(). */
void sis471_init(void);

#endif
