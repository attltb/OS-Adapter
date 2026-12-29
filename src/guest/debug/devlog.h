#ifndef GUEST_DEBUG_DEVLOG_H
#define GUEST_DEBUG_DEVLOG_H

#include <efi.h>
#include "tools/debug/config.h"

/* Unified TSC-stamped device-event ring for the Ctrl+Alt+A audio diag — the
 * timeline of HOW the sound pipeline reached the failing state (the dynamic
 * picture a point-in-time snapshot misses).  Each record is 16 bytes:
 *   { UINT64 tsc; UINT8 src; UINT8 type; UINT16 a; UINT32 b; }
 *
 * Sources / encodings:
 *   DEVLOG_PIC  : type = 0 RAISE / 1 INJECT / 2 EOI   a=irq   b=mIRR|(mISR<<8)
 *   DEVLOG_DMA  : type = 0 TC(autoinit reload / end)  a=chan  b=base_count
 *   DEVLOG_SB16 : type = SB16EV_*                     a,b per-event below
 */
enum { DEVLOG_PIC = 0, DEVLOG_DMA = 1, DEVLOG_SB16 = 2, DEVLOG_KBD = 3 };
/* SB16 events: CMD a=cmd byte; START a=mode(1=single,2=auto) b=length;
 *              IRQ a=irq b=dma.count(at raise); ACK a=irq b=mix_reg[0x82] after-clear */
enum { SB16EV_CMD = 0, SB16EV_START = 1, SB16EV_IRQ = 2, SB16EV_ACK = 3 };
/* KBD (i8042) events: SPARK a=byte presented to OBF b=cmd_byte (IRQ1 asserted);
 *                     READ60 a=byte b=(outb<<0|auxb<<1) before the read (guest consumes) */
enum { KBDEV_SPARK = 0, KBDEV_READ60 = 1 };

#if DEBUG_MODE >= 1 && DEBUG_DEVLOG
void   devlog_rec(UINT8 src, UINT8 type, UINT16 a, UINT32 b);
/* Copy the raw ring into dst; *out_total = lifetime record count (for wrap). */
UINT32 devlog_copy(void *dst, UINT32 cap, UINT32 *out_total);
/* Serial dump of the lifecycle summary + last events — for the deadlocked-host
 * stuck-detector (the meta-file Ctrl+Alt+A path is unreachable when hung). */
void   devlog_dump_summary(void);
/* Standalone dump of the whole ring to a META file (decode: tools/decode-devlog.py).
 * Safe from the BSP while the host is wedged.  General device-event instrument —
 * not audio-specific (the Ctrl+Alt+A audio diag just calls devlog_copy). */
void   devlog_dump_file(void);
void   devlog_dump_file_path(const char *path);
#else
static inline void   devlog_rec(UINT8 s, UINT8 t, UINT16 a, UINT32 b){(void)s;(void)t;(void)a;(void)b;}
static inline UINT32 devlog_copy(void *d, UINT32 c, UINT32 *n){(void)d;(void)c; if(n)*n=0; return 0;}
static inline void   devlog_dump_summary(void){}
static inline void   devlog_dump_file(void){}
static inline void   devlog_dump_file_path(const char *p){(void)p;}
#endif

#endif /* GUEST_DEBUG_DEVLOG_H */
