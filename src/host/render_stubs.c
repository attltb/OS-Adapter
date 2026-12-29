/*
 * src/host/render_stubs.c — dev-box render stub.
 *
 * hbp_fire (EFI-era host-breakpoint debug) is a no-op on the pivot.  The surface
 * buffers + render_ctx_init now live REAL in src/render/render_ctx.c (host malloc;
 * the old UEFI BS->AllocatePool path is retired).
 */
#include <efi.h>

void hbp_fire(UINT8 src, UINT8 local, const char *name) { (void)src; (void)local; (void)name; }
