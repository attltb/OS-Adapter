#ifndef UI_VERSION_H
#define UI_VERSION_H

/* The one place the app version is spelled — Setup (Main · bottom bar · Tools ▶
 * About), the POST screen's title, the Manager, the installer core (OSI_VERSION) and,
 * read from this line by the scripts (tools/osa-version.sh), the packages and the
 * install folder's boot/VERSION (DESIGN-SELF-UPDATE.md §구현 순서 1).
 *
 * Dotted numbers, compared number by number (osi_version_cmp: 0.7 < 0.7.1 < 0.10) —
 * a release that self-updates must be higher than every one before it.  Keep the
 * `#define OSA_VERSION "…"` line as it is: the scripts read it with sed. */
#define OSA_VERSION "0.8.2"

#endif
