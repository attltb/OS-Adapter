/*
 * test_snapshot.c — host-side canonical state dumper.
 *
 * See test_snapshot.h for wire format and purpose.
 */

#include "config.h"

#if DEBUG_MODE >= 1

#include "tools/debug/test_snapshot.h"
#include "tools/serial.h"
#include "guest/command.h"

/* ================================================================== */
/* Device registry                                                     */
/*                                                                     */
/* Each device with persistent internal state registers its dumper at  */
/* init time; the dumper is invoked on every snapshot between the BDA/ */
/* IVT emission and the [SNAP END] marker.                             */
/* ================================================================== */

#define MAX_DEVICES 16

static struct {
    const char              *name;
    test_snapshot_device_fn  fn;
} dev_reg[MAX_DEVICES];

static UINTN dev_count;

void test_snapshot_register_device(const char *name,
                                   test_snapshot_device_fn fn)
{
    if (dev_count >= MAX_DEVICES) {
        serial_print("[SNAP] register overflow name=");
        serial_print(name != NULL ? name : "(null)");
        serial_print("\n");
        return;
    }
    dev_reg[dev_count].name = name;
    dev_reg[dev_count].fn   = fn;
    dev_count++;
}

/* ================================================================== */
/* Memory range emission                                               */
/*                                                                     */
/* Dumps in 16-byte chunks: machine-parseable, human-scannable, and    */
/* aligned to common cacheline/paragraph boundaries — so a byte-level  */
/* diff naturally localizes to the struct field that moved.            */
/* ================================================================== */

static void dump_mem_range(const char *cat, UINT32 base, UINT32 len)
{
    for (UINT32 i = 0; i < len; i += 16) {
        UINT32 chunk = (len - i < 16) ? (len - i) : 16;
        serial_print("[SNAP mem cat=");
        serial_print(cat);
        serial_print(" off=0x");
        serial_print_hex32(base + i);
        serial_print(" len=");
        serial_print_hex8((UINT8)chunk);
        serial_print(" val=");
        for (UINT32 j = 0; j < chunk; j++)
            serial_print_hex8(mem_read8(base + i + j));
        serial_print("]\n");
    }
}

/* ================================================================== */
/* Public dump entry                                                   */
/* ================================================================== */

void test_snapshot_dump(void)
{
    serial_print("[SNAP BEGIN]\n");

    /* IVT: real-mode interrupt vector table, 256 × 4B = 1 KB at GPA 0. */
    dump_mem_range("ivt", 0x0000, 0x0400);

    /* BDA: BIOS data area, fixed 256 B at segment 0x0040. */
    dump_mem_range("bda", 0x0400, 0x0100);

    for (UINTN i = 0; i < dev_count; i++)
        if (dev_reg[i].fn != NULL)
            dev_reg[i].fn();

    serial_print("[SNAP END]\n");
}

#endif /* DEBUG_MODE >= 1 */
