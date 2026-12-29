/*
 * host_breakpoint.c — Named host-side breakpoints.
 *
 * Maintains a bitmask table indexed by (src, local) to track which
 * host breakpoints are enabled.  When CHECKPOINT(src, local, name)
 * fires and the breakpoint is enabled, emits the name on COM1 and
 * enters the COM2 interactive command loop (checkpoint_break).
 *
 * The table uses 256 bytes per source module (one bit per local ID),
 * with a fixed number of source slots.  Total memory: 256 * 32 = 8KB.
 */

#include "config.h"

#if DEBUG_MODE >= 1

#include "tools/debug/host_breakpoint.h"
#include "tools/debug/checkpoint.h"
#include "tools/serial.h"

/* ================================================================== */
/* Enable/disable bitmask table                                        */
/*                                                                     */
/* enabled[src][local / 8] & (1 << (local % 8))                       */
/* 256 source slots × 32 bytes each = 8 KB total.                     */
/* ================================================================== */

#define HBP_MAX_SRC    256
#define HBP_BYTES_PER  32   /* 256 bits = 256 local IDs per source */

static UINT8 enabled[HBP_MAX_SRC][HBP_BYTES_PER];

BOOLEAN hbp_is_enabled(UINT8 src, UINT8 local)
{
    return (enabled[src][local >> 3] & (1 << (local & 7))) != 0;
}

void hbp_enable(UINT8 src, UINT8 local)
{
    enabled[src][local >> 3] |= (UINT8)(1 << (local & 7));
}

void hbp_disable(UINT8 src, UINT8 local)
{
    enabled[src][local >> 3] &= (UINT8)~(1 << (local & 7));
}

void hbp_enable_src(UINT8 src)
{
    for (int i = 0; i < HBP_BYTES_PER; i++)
        enabled[src][i] = 0xFF;
}

void hbp_disable_src(UINT8 src)
{
    for (int i = 0; i < HBP_BYTES_PER; i++)
        enabled[src][i] = 0x00;
}

void hbp_disable_all(void)
{
    for (int s = 0; s < HBP_MAX_SRC; s++)
        for (int i = 0; i < HBP_BYTES_PER; i++)
            enabled[s][i] = 0x00;
}

/* ================================================================== */
/* Fire — called from CHECKPOINT macro                                 */
/* ================================================================== */

void hbp_fire(UINT8 src, UINT8 local, const char *name)
{
    if (!hbp_is_enabled(src, local))
        return;

    serial_print("[CHK] ");
    serial_print(name);
    serial_print("\n");

    checkpoint_break();
}

#endif /* DEBUG_MODE >= 1 */
