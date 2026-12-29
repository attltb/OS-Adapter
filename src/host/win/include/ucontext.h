/* host/win/include — a stand-in for the POSIX header of this name on Windows (host/win/compat.h · compat.c). */
/* The VMM's fault handlers (SIGSEGV · SIGFPE) read the interrupted context through it.  No POSIX signals on Windows:
 * they never run there yet (the box runner moves them to a vectored exception handler — CONTEXT, not ucontext). */
#pragma once
#include <stdint.h>
typedef long long greg_t;
enum { REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15, REG_RDI, REG_RSI, REG_RBP, REG_RBX, REG_RDX,
       REG_RAX, REG_RCX, REG_RSP, REG_RIP, REG_EFL, REG_CSGSFS, REG_ERR, REG_TRAPNO, REG_OLDMASK, REG_CR2, NGREG };
struct _libc_fpxreg { unsigned short significand[4], exponent, padding[3]; };
struct _libc_xmmreg { uint32_t element[4]; };
struct _libc_fpstate { uint16_t cwd, swd, ftw, fop; uint64_t rip, rdp; uint32_t mxcsr, mxcr_mask;
                       struct _libc_fpxreg _st[8]; struct _libc_xmmreg _xmm[16]; uint32_t padding[24]; };
typedef struct { greg_t gregs[NGREG]; struct _libc_fpstate *fpregs; unsigned long long reserved[8]; } mcontext_t;
typedef struct ucontext_t { unsigned long uc_flags; struct ucontext_t *uc_link; mcontext_t uc_mcontext; } ucontext_t;
