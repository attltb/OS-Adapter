/*
 * Minimal <inttypes.h> shim — printf format macros for fixed-width
 * integer types.  lwext4 uses these in debug ext4_dbg() formats; our
 * CONFIG_DEBUG_PRINTF=0 elides those formats but the include itself
 * still happens.
 */

#ifndef LWEXT4_SHIM_INTTYPES_H
#define LWEXT4_SHIM_INTTYPES_H

#include <stdint.h>

#define PRIu8  "u"
#define PRIu16 "u"
#define PRIu32 "u"
#define PRIu64 "lu"

#define PRId8  "d"
#define PRId16 "d"
#define PRId32 "d"
#define PRId64 "ld"

#define PRIx8  "x"
#define PRIx16 "x"
#define PRIx32 "x"
#define PRIx64 "lx"

#define PRIo8  "o"
#define PRIo16 "o"
#define PRIo32 "o"
#define PRIo64 "lo"

#endif /* LWEXT4_SHIM_INTTYPES_H */
