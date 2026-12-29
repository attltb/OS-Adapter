/*
 * src/host/shim/efi.h — minimal EFI scalar-type shim for the KVM dev-box.
 *
 * The KVM backend (src/kvm.c) and the abstraction header (src/vm.h) are written
 * against gnu-efi's <efi.h>, but the dev-box builds them as an ordinary hosted
 * (glibc) Linux program — gnu-efi's freestanding efi.h does not compile cleanly
 * there.  This shim shadows <efi.h> on the include path and supplies ONLY the handful
 * of scalar typedefs the shared sources actually use.  It is the only <efi.h>
 * the pivot build sees — the gnu-efi EFI app it once shadowed no longer exists.
 */
#ifndef KVM_DEVBOX_EFI_SHIM_H
#define KVM_DEVBOX_EFI_SHIM_H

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
typedef uintptr_t UINTN;
typedef intptr_t  INTN;
typedef unsigned char  BOOLEAN;
typedef char      CHAR8;
typedef uint16_t  CHAR16;
typedef void      VOID;
typedef UINTN     EFI_STATUS;
typedef void     *EFI_HANDLE;   /* opaque on the pivot — referenced only by a few
                                 * EFI-era declarations the pivot never calls;
                                 * never dereferenced here. */

#ifndef TRUE
#define TRUE  ((BOOLEAN)1)
#endif
#ifndef FALSE
#define FALSE ((BOOLEAN)0)
#endif

/* uefi_call_wrapper — gnu-efi's call ABI; on the dev-box (x86_64-flat) a plain
 * call.  Kept for the few EFI-era call sites the pivot still has. */
#ifndef uefi_call_wrapper
#define uefi_call_wrapper(f, n, ...) ((f)(__VA_ARGS__))
#endif

/* §jit-abi (박스 러너 0b · 2026-11-25) — the code the JIT emits (and jem · dslc generate) speaks SysV AMD64: arguments in
 * rdi·rsi·rdx·rcx·r8·r9, a 16-byte struct back in rax:rdx, no shadow space, rsi/rdi/xmm6-15 scratch.  Windows C is the MS
 * x64 ABI.  So every C function the JIT calls — and every function pointer type through which C calls into JIT code —
 * carries JIT_ABI; the compiler then does the conversion at the C side of the edge (Linux: nothing changes).
 *   JIT_C_ADDR(f) — the ONLY way to take a C function's address for emitted code: it redeclares `f` with JIT_ABI, and clang
 *                   refuses a calling convention that differs from f's first declaration — so a forgotten mark is a compile
 *                   error on Windows, not a crash.  Function-pointer types (mmio_read_fn …) carry JIT_ABI for the same reason. */
#ifdef _WIN32
#define JIT_ABI __attribute__((sysv_abi))
#else
#define JIT_ABI
#endif
#define JIT_C_ADDR(f) ({ extern __typeof__(f) f JIT_ABI; (UINT64)(UINTN)&f; })

/* EFI_PAGE_SIZE — gnu-efi's 4 KiB page constant (i440fx/vga ROM allocation). */
#ifndef EFI_PAGE_SIZE
#define EFI_PAGE_SIZE 4096
#endif

/* EFI_STATUS codes used by src/ (gnu-efi encodes errors with the high bit set;
 * the exact value only matters as a non-zero failure marker on the dev-box).
 * The full standard set is listed so a device source pulled into a later
 * increment never re-trips a "constant undeclared" compile error. */
#define EFIERR(x)             (((EFI_STATUS)0x8000000000000000ULL) | (x))
#define EFI_ERROR(a)          (((INTN)(EFI_STATUS)(a)) < 0)
#define EFI_SUCCESS               ((EFI_STATUS)0)
#define EFI_LOAD_ERROR            EFIERR(1)
#define EFI_INVALID_PARAMETER     EFIERR(2)
#define EFI_UNSUPPORTED           EFIERR(3)
#define EFI_BAD_BUFFER_SIZE       EFIERR(4)
#define EFI_BUFFER_TOO_SMALL      EFIERR(5)
#define EFI_NOT_READY             EFIERR(6)
#define EFI_DEVICE_ERROR          EFIERR(7)
#define EFI_WRITE_PROTECTED       EFIERR(8)
#define EFI_OUT_OF_RESOURCES      EFIERR(9)
#define EFI_VOLUME_CORRUPTED      EFIERR(10)
#define EFI_VOLUME_FULL           EFIERR(11)
#define EFI_NO_MEDIA              EFIERR(12)
#define EFI_MEDIA_CHANGED         EFIERR(13)
#define EFI_NOT_FOUND             EFIERR(14)
#define EFI_ACCESS_DENIED         EFIERR(15)
#define EFI_NO_RESPONSE           EFIERR(16)
#define EFI_NO_MAPPING            EFIERR(17)
#define EFI_TIMEOUT               EFIERR(18)
#define EFI_NOT_STARTED           EFIERR(19)
#define EFI_ALREADY_STARTED       EFIERR(20)
#define EFI_ABORTED               EFIERR(21)
#define EFI_INCOMPATIBLE_VERSION  EFIERR(25)
#define EFI_SECURITY_VIOLATION    EFIERR(26)
#define EFI_CRC_ERROR             EFIERR(27)
#define EFI_END_OF_MEDIA          EFIERR(28)
#define EFI_END_OF_FILE           EFIERR(31)
#define EFI_INVALID_LANGUAGE      EFIERR(32)
#define EFI_COMPROMISED_DATA      EFIERR(33)

#endif /* KVM_DEVBOX_EFI_SHIM_H */
