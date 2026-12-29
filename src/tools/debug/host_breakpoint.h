#ifndef TOOLS_DEBUG_HOST_BREAKPOINT_H
#define TOOLS_DEBUG_HOST_BREAKPOINT_H

#include <efi.h>
#include "config.h"

/*
 * host_breakpoint.h — Named host-side breakpoints (CHECKPOINT macro).
 *
 * Host breakpoints are identified by a 2-byte ID:
 *   - src   (1 byte): source module, assigned via hbp_src enum below
 *   - local (1 byte): sequential number within that module
 *
 * Breakpoints are OFF by default.  Enable/disable at runtime via COM2
 * commands ('H'/'h' + src + local) without rebuilding.
 *
 * When disabled: CHECKPOINT() is a complete no-op (zero cost).
 * When enabled:  emits "[CHK] name" on COM1, then enters checkpoint_break().
 *
 * DEBUG_MODE == 0: CHECKPOINT() compiles to nothing.
 */

/* ================================================================== */
/* Source module IDs — add new modules here                            */
/* ================================================================== */

enum hbp_src {
    HBP_POST            = 0x01,
    HBP_BOOT            = 0x02,
    HBP_INT13H          = 0x03,
    HBP_INT10H          = 0x04,
    HBP_INT15H          = 0x05,
    HBP_INT16H          = 0x06,
    HBP_VM              = 0x07,
    HBP_VGA             = 0x08,
    HBP_DISK            = 0x09,
    HBP_KBD             = 0x0A,
    HBP_PCI             = 0x0B,

    /* BIOS interrupt handlers — per file */
    HBP_INT08H          = 0x20,
    HBP_INT09H          = 0x21,
    HBP_INT0EH          = 0x22,
    HBP_INT11H          = 0x23,
    HBP_INT12H          = 0x24,
    HBP_INT14H          = 0x25,
    HBP_INT17H          = 0x26,
    HBP_INT18H          = 0x27,
    HBP_INT19H          = 0x28,
    HBP_INT1AH          = 0x29,
    HBP_INT1AH_PCI      = 0x2A,
    HBP_INT70H          = 0x2B,
    HBP_INT75H          = 0x2C,
    HBP_INT76H          = 0x2D,

    /* INT 13h sub-dispatchers */
    HBP_INT13H_FLOPPY   = 0x30,
    HBP_INT13H_HD       = 0x31,
    HBP_INT13H_CDROM    = 0x32,
    HBP_INT13H_CDEMU    = 0x33,
    HBP_INT13H_ELTORITO = 0x34,

    /* INT 15h sub-modules */
    HBP_INT15H_MOUSE    = 0x40,

    /* VGA INT 10h sub-modules (HBP_INT10H = main dispatcher + 00h-0Fh/13h) */
    HBP_INT10H_PALETTE  = 0x50,
    HBP_INT10H_FONT     = 0x51,
    HBP_INT10H_CONFIG   = 0x52,
    HBP_INT10H_VBE      = 0x53,

    /* 0x00 is reserved (never use) */
};

/* ================================================================== */
/* API                                                                 */
/* ================================================================== */

#if DEBUG_MODE >= 1

/* Check if a host breakpoint is enabled. */
BOOLEAN hbp_is_enabled(UINT8 src, UINT8 local);

/* Enable a host breakpoint (called from COM2 'H' command). */
void hbp_enable(UINT8 src, UINT8 local);

/* Disable a host breakpoint (called from COM2 'h' command). */
void hbp_disable(UINT8 src, UINT8 local);

/* Enable all host breakpoints for a source module. */
void hbp_enable_src(UINT8 src);

/* Disable all host breakpoints for a source module. */
void hbp_disable_src(UINT8 src);

/* Disable all host breakpoints. */
void hbp_disable_all(void);

#else

static inline BOOLEAN hbp_is_enabled(UINT8 s, UINT8 l) { (void)s; (void)l; return FALSE; }
static inline void hbp_enable(UINT8 s, UINT8 l) { (void)s; (void)l; }
static inline void hbp_disable(UINT8 s, UINT8 l) { (void)s; (void)l; }
static inline void hbp_enable_src(UINT8 s) { (void)s; }
static inline void hbp_disable_src(UINT8 s) { (void)s; }
static inline void hbp_disable_all(void) {}

#endif

/* ================================================================== */
/* CHECKPOINT(src, local, name)                                        */
/*                                                                     */
/* Host-side breakpoint marker.  No cost when disabled.                */
/*                                                                     */
/*   src   — hbp_src enum value (module ID)                            */
/*   local — sequential number within the module (0x01, 0x02, ...)     */
/*   name  — human-readable string literal (for COM1 log)              */
/*                                                                     */
/* DEBUG_MODE == 0: compiles to nothing.                               */
/* DEBUG_MODE >= 1, breakpoint disabled: one function call + return.   */
/* DEBUG_MODE >= 1, breakpoint enabled: COM1 log + checkpoint_break(). */
/* ================================================================== */

#if DEBUG_MODE >= 1
void hbp_fire(UINT8 src, UINT8 local, const char *name);

#  define CHECKPOINT(src, local, name) \
       hbp_fire((src), (local), (name))
#else
#  define CHECKPOINT(src, local, name) ((void)0)
#endif

#endif /* TOOLS_DEBUG_HOST_BREAKPOINT_H */
