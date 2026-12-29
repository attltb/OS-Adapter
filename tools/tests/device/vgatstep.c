/* vgatrans.c in step mode — each transition holds until a key arrives, so the
 * two axes can be photographed at the same step.  See srstep.c for why a CRC
 * column alone is not enough to act on. */
#define STEP_MODE 1
#include "vgatrans.c"
