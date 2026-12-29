/*
 * vga_trace.h — VGA activity recorder: what a real workload actually does
 * to the video hardware, recorded well enough to be REPLAYED.
 *
 * WHY THIS EXISTS.  Every attempt to write a video verifier from an imagined
 * feature list has under-covered the device: Mode X, palette fades, mid-frame
 * CRTC scrolling / split screen, chained page flips and the odd write-mode 3
 * blit are exactly the things a from-memory axis list omits, and exactly the
 * things that broke.  So we stop guessing.  We record what Keen / Second
 * Reality / POP / Windows really do, derive the scenario set from the
 * recording, and only then write the verifier.  Trace -> coverage -> scenario,
 * never the other way round.
 *
 * WHAT IT MUST CAPTURE TO BE REPLAYABLE (each of these is a bug class we hit):
 *   - every indexed register write, WITH ITS RASTER POSITION.  A CRTC write is
 *     a different feature depending on when in the frame it lands: at vblank
 *     it is a page flip, mid-frame it is a split/raster effect.  A trace
 *     without (frame, line) cannot tell them apart and cannot replay either.
 *   - DAC bursts as bursts (a 256-entry fade step is one event, not 768).
 *   - VRAM writes as ACCESS CLASSES, not bytes: the tuple (write mode,
 *     shift/chain state, map mask, bit mask, set/reset, ROP, map select, bank)
 *     with the address span it covered.  The verifier reproduces the class and
 *     the span with its own deterministic pattern — pixels need not match the
 *     app, device state must.
 *   - the resulting mode decision, so a scenario can assert the geometry it
 *     believes it set.
 *
 * COST WHEN DISARMED: one load+branch on g_vgatr_on per traced event.  The
 * ring is armed at runtime (VGATRACE=1); this is permanent verification
 * infrastructure, not the temporary instrumentation of DEBUG-INFRA §8.5.
 */

#ifndef GUEST_VGA_VGA_TRACE_H
#define GUEST_VGA_VGA_TRACE_H

#include <efi.h>
#include "tools/debug/config.h"

/* Record types.  Field meanings are per-type; the decoder
 * (tools/decode-vga-trace.py) is the readable spec. */
enum {
    VGATR_REGW    = 1,  /* a=port&0xFF  b=index (0xFFFF if not indexed)  c=value */
    VGATR_DACBURST= 2,  /* b=start index  c=count(bytes)  d=crc32 of the bytes */
    VGATR_POLL    = 3,  /* a=port&0xFF  c=count of 0x3DA/0x3BA reads in the frame */
    VGATR_VRAM    = 4,  /* class epoch: a=write mode  b=class key  c=count  d=span key */
    VGATR_VSPAN   = 5,  /* b=min addr  c=max addr  d=distinct-byte estimate */
    VGATR_MODE    = 6,  /* b=w|(h<<16)  c=bpp|(kind<<8)|(flags<<16)  d=vtotal_usec */
    VGATR_BLT     = 7,  /* a=rop  b=mode|(bpp<<8)  c=w|(h<<16)  d=dst addr */
    VGATR_FRAME   = 8,  /* frame boundary; c = frame index */
    VGATR_NOTE    = 9,  /* b = free tag (phase marker injected by the harness) */
    VGATR_MAP     =11,  /* aperture mapping decision: a=state(1=trap,2=+read)
                         * b=flags(chain4|packed<<1|scaled<<2|gfx<<3|map<<4)
                         * c=map_mask.  Marks the periods the recorder is BLIND
                         * to: an untrapped aperture takes guest writes straight
                         * to VRAM without passing vga_mem_write. */
    VGATR_RUN     =10,  /* register-write storm: a=port  b=index  c=count
                         * d = OR | (AND<<8) | (first<<16) | (last<<24)
                         * line = first scanline, rsv = last scanline */
};

/* Render-path kinds for VGATR_MODE (a).  This is the DEVICE's own statement of
 * how it decided to read VRAM this frame — the thing a scenario asserts.  The
 * IL/LEG split on the Cirrus paths is deliberate: the two representations are
 * the active bug source, so a trace has to say which one served the frame. */
enum {
    VGATR_K_NONE              = 0,
    VGATR_K_S3                = 1,
    VGATR_K_VBE               = 2,
    VGATR_K_CL_TEXT           = 3,
    VGATR_K_CL_PLANAR16_IL    = 4,
    VGATR_K_CL_PLANAR16_LEG   = 5,
    VGATR_K_CL_PACKED_VGA_IL  = 6,
    VGATR_K_CL_PACKED_VGA_LEG = 7,
    VGATR_K_CL_PACKED_SVGA    = 8,
    VGATR_K_VGA_GFX           = 9,
    VGATR_K_VGA_TEXT          = 10,
    VGATR_K_CL_CGA_IL         = 11,
    VGATR_K_CL_CGA_LEG        = 12,
};

/* Key marker for linear-framebuffer writes (no plane pipeline): bit 31 set,
 * bpp in bits 8..15.  Distinguishable from a VGA class key, which never sets
 * bit 31. */
#define VGATR_KEY_LFB  0x80000000u

/* Class-key packing for VGATR_VRAM (b), mirrored in the decoder:
 *   bits  0.. 1  write mode        bits  2.. 3  shift_reg
 *   bit   4      chain4            bit   5      chain_odd_even
 *   bit   6      odd_even(SR04)    bits  7.. 8  memory_mapping
 *   bits  9..12  map mask          bits 13..16  set/reset
 *   bits 17..20  enable set/reset  bits 21..22  raster op
 *   bits 23..25  data rotate       bit  26      read mode
 *   bits 27..30  read map select
 * The bit mask (GR08) and the bank go in d: bitmask | (bank << 8).
 */

#if DEBUG_MODE >= 1

extern int g_vgatr_on;      /* armed?  read directly at hot call sites */


void vgatr_init(void);                       /* arm from VGATRACE */
void vgatr_regw(UINT16 port, UINT8 value);   /* top of vga_io_write */
void vgatr_poll(UINT16 port);                /* 0x3DA / 0x3BA read */
void vgatr_vramw(UINT32 addr, UINT32 size);  /* trapped VRAM write */
void vgatr_mode(UINT16 w, UINT16 h, UINT8 bpp, UINT8 kind, UINT16 flags,
                UINT32 vtotal_us);
void vgatr_blt(UINT8 rop, UINT8 mode, UINT8 bpp, UINT16 w, UINT16 h,
               UINT32 dst);
void vgatr_map(UINT8 state, UINT16 flags, UINT32 map_mask);
void vgatr_frame(void);                      /* frame produced (raster anchor) */
void vgatr_note(UINT32 tag);                 /* harness phase marker */
void vgatr_dump(const char *path);           /* flush aggregates + write file */

#else
static inline void vgatr_init(void) {}
static inline void vgatr_regw(UINT16 p, UINT8 v) { (void)p; (void)v; }
static inline void vgatr_poll(UINT16 p) { (void)p; }
static inline void vgatr_vramw(UINT32 a, UINT32 s) { (void)a; (void)s; }
static inline void vgatr_mode(UINT16 w, UINT16 h, UINT8 b, UINT8 k, UINT16 f,
                              UINT32 t) { (void)w;(void)h;(void)b;(void)k;(void)f;(void)t; }
static inline void vgatr_blt(UINT8 r, UINT8 m, UINT8 b, UINT16 w, UINT16 h,
                             UINT32 d) { (void)r;(void)m;(void)b;(void)w;(void)h;(void)d; }
static inline void vgatr_map(UINT8 s, UINT16 f, UINT32 m) { (void)s;(void)f;(void)m; }
static inline void vgatr_frame(void) {}
static inline void vgatr_note(UINT32 t) { (void)t; }
static inline void vgatr_dump(const char *p) { (void)p; }
#define g_vgatr_on 0
#endif

#endif /* GUEST_VGA_VGA_TRACE_H */
