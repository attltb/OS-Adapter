#ifndef HOST_CLOCK_H
#define HOST_CLOCK_H

#include <efi.h>

/*
 * host_clock.h — what time it is, on the appliance (docs/host/DESIGN-HOST-CLOCK.md).
 *
 * The computer's clock chip holds digits and no zone: Windows keeps local time in it, Linux UTC, and a multi-boot
 * computer's chip changes hands.  Our kernel reads it as UTC, so its clock — the guest clock's starting value,
 * capture names, file dates — is off by the zone on one kind of computer or the other.  This sets the Linux clock and
 * TZ right: from the user's time zone (pref_cfg timezone) and what the chip holds (host_cfg chip · chip_seen), then
 * from an internet time server (osa-install clock-net) whatever the chip holds.
 *
 * The chip itself is never written — it is the other systems'.  Only with OSA_CLOCK in the environment
 * (appliance-init): a window on a desktop has that system's clock and zone.  No zone chosen = nothing is set.
 */

/* Start of main, before any thread (it sets TZ). */
void    host_clock_start(void);

/* 1 Hz, from the guest clock: internet time came after the start → the Linux clock is set, TRUE once, *delta = the
 * seconds it moved.  A flag test once settled (or off the appliance). */
BOOLEAN host_clock_arrived(INT64 *delta);

#endif /* HOST_CLOCK_H */
