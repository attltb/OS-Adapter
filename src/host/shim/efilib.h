/*
 * src/host/shim/efilib.h — minimal <efilib.h> shim for the KVM dev-box.
 *
 * Companion to efi.h.  Several src/ headers the real run loop pulls in
 * (render/surface.h, render/fb.h, ...) include <efilib.h> for a few EFI
 * protocol/handle types used only in declarations the dev-box never calls.
 * This shim shadows <efilib.h> on the include path and supplies just those
 * opaque types so the headers compile under glibc.  It is the only <efilib.h>
 * the pivot build sees; the gnu-efi original it shadowed no longer exists.
 */
#ifndef KVM_DEVBOX_EFILIB_SHIM_H
#define KVM_DEVBOX_EFILIB_SHIM_H

#include <efi.h>   /* the dev-box scalar shim */
#include <string.h>

typedef void *EFI_EVENT;
typedef struct _EFI_SYSTEM_TABLE  EFI_SYSTEM_TABLE;
typedef struct _EFI_BOOT_SERVICES EFI_BOOT_SERVICES;
typedef struct _EFI_GRAPHICS_OUTPUT_PROTOCOL EFI_GRAPHICS_OUTPUT_PROTOCOL;
/* EFI_HANDLE, EFI_SUCCESS and friends now live in the efi.h shim. */

/* gnu-efi memory helpers — the original gnu-efi efilib.h provided these; the
 * pivot maps them to libc.  CopyMem is memmove (handles overlap). */
static inline void CopyMem(void *d, const void *s, UINTN n) { memmove(d, s, (size_t)n); }
static inline void ZeroMem(void *d, UINTN n) { memset(d, 0, (size_t)n); }
static inline void SetMem(void *d, UINTN n, UINT8 v) { memset(d, (int)v, (size_t)n); }

#endif /* KVM_DEVBOX_EFILIB_SHIM_H */
