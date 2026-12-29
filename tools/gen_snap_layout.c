/*
 * gen_snap_layout.c — emit struct offsets used by tools/snap_inspect.py.
 *
 * snap_inspect.py needs to decode device-TLV payloads (vram, PAM, ROM)
 * but the head-section sizes (e.g. VGA_SNAP_HEAD_BYTES =
 * offsetof(vga_state_t, vtotal_lines)) are compile-time constants
 * baked into the EFI build, not stored in the snapshot file.  This
 * native helper computes them by including the same header files the
 * EFI app uses (via tools/snap_layout_shim/efi.h, a minimal stand-in
 * for <efi.h>) and writes a JSON file the Python tool reads.
 *
 * Build: $(CC) -I tools/snap_layout_shim -I src -o build/gen_snap_layout
 *                tools/gen_snap_layout.c
 * Run:   build/gen_snap_layout > build/snap_layout.json
 *
 * Add new entries here whenever snap_inspect.py grows a new decoder.
 * The shim is intentionally minimal — if a header drags in real UEFI
 * features, extend the shim before extending this file.
 */

#include <stdio.h>
#include <stddef.h>

#include "guest/vga/vga_state.h"

int main(void)
{
    printf("{\n");
    printf("  \"snapshot_version\": 5,\n");
    printf("  \"vga\": {\n");
    /* v7: the payload starts with the 86Box-compatible exchange core, and the
     * VRAM stream begins right after it.  The struct head did NOT go away — it
     * moved to the trailing 'VOSA' appendix — so both numbers are emitted:
     * core_bytes locates the VRAM, head_bytes still sizes the appendix.
     *
     * ★core_bytes repeats the layout arithmetic that vga_snap_core_t (our
     *   vga_device.c) and osa_vga_hdr_t (86Box osa_snap_vga.c) each assert on
     *   their own side.  Three copies is one too many, but the struct lives in
     *   a .c on both axes; the two _Static_asserts are what keep this honest,
     *   so change all three together or they will drift. */
    printf("    \"core_bytes\": %d,\n", 20 + 256 * 3 + 32 + 16 + 768);
    printf("    \"head_bytes\": %zu,\n",
           (size_t)offsetof(vga_state_t, vtotal_lines));
    printf("    \"vram_bytes\": %zu\n",
           (size_t)VBE_DISPI_TOTAL_VIDEO_MEMORY_BYTES);
    printf("  }\n");
    printf("}\n");
    return 0;
}
