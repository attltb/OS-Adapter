/*
 * tools/tests/device/srstep.c — srfeat.c in step mode.
 *
 * Same scenarios, but each one holds on screen until a key arrives.  That is
 * what makes a VISUAL A/B possible: drive both axes with the same number of
 * keystrokes and screenshot at the same scenario index.  A CRC mismatch says
 * two screens differ; it does not say whether by one pixel or by everything.
 */
#define STEP_MODE 1
#include "srfeat.c"
