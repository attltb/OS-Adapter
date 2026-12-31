/*
 * snap_layout_shim/efi.h - minimal stand-in for <efi.h>, used only by
 * tools/gen_snap_layout.c.  Provides the UEFI scalar typedefs that
 * src/guest device headers depend on so they parse under a native host
 * compiler.  Nothing beyond scalar typedefs is provided - the layout
 * generator only needs offsetof and sizeof, never calls UEFI APIs.
 *
 * If a header included from gen_snap_layout.c starts pulling in real
 * UEFI features, add the typedef here rather than dragging in the
 * real efi.h (which would force a freestanding compile environment).
 */
#ifndef _SNAP_LAYOUT_SHIM_EFI_H_
#define _SNAP_LAYOUT_SHIM_EFI_H_

#include <stdint.h>
#include <stddef.h>

typedef uint8_t   UINT8;
typedef uint16_t  UINT16;
typedef uint32_t  UINT32;
typedef uint64_t  UINT64;
typedef int8_t    INT8;
typedef int16_t   INT16;
typedef int32_t   INT32;
typedef int64_t   INT64;
typedef uint8_t   BOOLEAN;
typedef uintptr_t UINTN;
typedef intptr_t  INTN;
typedef uint16_t  CHAR16;
typedef char      CHAR8;

#define TRUE  1
#define FALSE 0

#ifndef JIT_ABI
#define JIT_ABI   /* the calling convention does not change a struct */
#endif

#endif
