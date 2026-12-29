#include "render/fb.h"
#include "tools/serial.h"
#include "tools/debug/config.h"

fb_state_t fb;

/* ================================================================== */
/* Pixel format                                                       */
/* ================================================================== */

UINT32 fb_color_to_hw(UINT32 c)
{
    if (!fb.swap_rb) return c;
    /* API = 0x00RRGGBB → HW = 0x00BBGGRR */
    UINT32 r = (c >> 16) & 0xFF;
    UINT32 g = (c >>  8) & 0xFF;
    UINT32 b = (c      ) & 0xFF;
    return (b << 16) | (g << 8) | r;
}

/* ================================================================== */
/* Dirty region tracking (backbuffer only)                            */
/* ================================================================== */

static UINT32 dirty_min_y, dirty_max_y;

static void dirty_reset(void)
{
    dirty_min_y = fb.height;
    dirty_max_y = 0;
}

void fb_dirty_mark(UINT32 y, UINT32 h)
{
    if (!fb.backbuf) return;
    if (y < dirty_min_y) dirty_min_y = y;
    UINT32 bottom = y + h;
    if (bottom > dirty_max_y) dirty_max_y = bottom;
}

/* ================================================================== */
/* GOP Protocol (gnu-efi compatible)                                  */
/* ================================================================== */

/* gnu-efi may not define GOP — define what we need */

#ifndef EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID

#define EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID \
    { 0x9042a9de, 0x23dc, 0x4a38, \
      { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } }

typedef enum {
    PixelRedGreenBlueReserved8BitPerColor,
    PixelBlueGreenRedReserved8BitPerColor,
    PixelBitMask,
    PixelBltOnly,
    PixelFormatMax
} EFI_GRAPHICS_PIXEL_FORMAT;

typedef struct {
    UINT32                    Version;
    UINT32                    HorizontalResolution;
    UINT32                    VerticalResolution;
    EFI_GRAPHICS_PIXEL_FORMAT PixelFormat;
    /* We don't need PixelInformation or the rest for init */
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    UINT32                                MaxMode;
    UINT32                                Mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
    UINTN                                 SizeOfInfo;
    EFI_PHYSICAL_ADDRESS                  FrameBufferBase;
    UINTN                                 FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct _EFI_GRAPHICS_OUTPUT_PROTOCOL EFI_GRAPHICS_OUTPUT_PROTOCOL;

struct _EFI_GRAPHICS_OUTPUT_PROTOCOL {
    VOID                                 *QueryMode;  /* not used */
    VOID                                 *SetMode;    /* not used */
    VOID                                 *Blt;        /* not used — we write FB directly */
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE    *Mode;
};

#endif /* EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID */

static EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;



/* ================================================================== */
/* Flush + Clear                                                      */
/* ================================================================== */

void fb_flush(void)
{
    if (!fb.initialized) return;

    if (fb.backbuf && dirty_min_y < dirty_max_y) {
        /* Copy dirty rows from backbuf to hardware FB */
        for (UINT32 row = dirty_min_y; row < dirty_max_y; row++) {
            UINT32 *src = fb.backbuf + row * fb.width;
            UINT32 *dst = fb.base + row * fb.pixels_per_line;
            CopyMem(dst, src, fb.width * 4);
        }
        dirty_reset();
    }

    /* sfence: flush CPU write-combining buffers */
    __asm__ volatile("sfence" ::: "memory");
}

void fb_clear(UINT32 color)
{
    if (!fb.initialized) return;
    UINT32 hw = fb_color_to_hw(color);

    for (UINT32 y = 0; y < fb.height; y++) {
        UINT32 *row = fb.draw + y * fb.draw_stride;
        for (UINT32 x = 0; x < fb.width; x++)
            row[x] = hw;
    }
    fb_dirty_mark(0, fb.height);
}

/* Bare-metal boot-progress marker (DEBUG_BOOT_MARKERS).  Paints `stage` small
 * colored blocks in the bottom-right corner of the HARDWARE framebuffer
 * DIRECTLY (fb.base, not the backbuffer) so it shows immediately with no flush
 * and survives backbuffer flushes that don't dirty the corner.  Re-paints blocks
 * 1..stage every call, so a full clear between markers is undone by the next
 * call.  The corner sits in the (unscaled) letterbox border, outside the guest
 * render region.  Read the BLOCK COUNT to localize a hang: it equals the last
 * code stage reached before the machine stopped.  No-op when the flag is 0. */
void boot_marker(int stage)
{
#if DEBUG_BOOT_MARKERS
    if (!fb.initialized || !fb.base || fb.width < 256 || fb.height < 64) return;
    static const UINT32 pal[8] = {
        0xFF0000, 0x00FF00, 0x4080FF, 0xFFFF00, 0xFF00FF, 0x00FFFF, 0xFFFFFF, 0xFF8000 };
    const UINT32 sz = 14, gap = 4, pad = 6;
    UINT32 y0 = fb.height - sz - pad;
    for (int k = 0; k < stage && k < 16; k++) {
        UINT32 x0 = fb.width - (UINT32)(k + 1) * (sz + gap) - pad;   /* rightmost block = stage 1 */
        UINT32 c  = fb_color_to_hw(pal[k & 7]);
        for (UINT32 y = y0; y < y0 + sz; y++) {
            UINT32 *row = fb.base + (UINTN)y * fb.pixels_per_line;
            for (UINT32 x = x0; x < x0 + sz; x++) row[x] = c;
        }
    }
#else
    (void)stage;
#endif
}

#if DEBUG_BOOT_MARKERS
/* Count-encoding progress BAR (not a flickering block — a freeze loses a flicker
 * but PRESERVES a bar's length).  Each call grows the bar by a fixed step (first
 * call = a clearly-visible stub).  After a hang/crash the FROZEN length tells how
 * many times the call site ran before the machine stopped: empty = ran 0 times,
 * a long bar = ran many.  Top-left, stacked by `row`.  Redraws 0..len each call so
 * an intervening clear is undone. */
static void boot_bar(UINT32 *counter, UINT32 y0, UINT32 color)
{
    if (!fb.initialized || !fb.base || fb.width < 160 || fb.height < 64) return;
    UINT32 n = ++(*counter);
    UINT32 maxlen = fb.width / 3;
    UINT32 len = 14 + (n - 1) * 4;                    /* n=1 → 14px stub, then +4px/call */
    if (len > maxlen) len = maxlen;
    UINT32 c = fb_color_to_hw(color);
    for (UINT32 y = y0; y < y0 + 12; y++) {
        UINT32 *row = fb.base + (UINTN)y * fb.pixels_per_line;
        for (UINT32 x = 6; x < 6 + len; x++) row[x] = c;
    }
}
#endif

/* Dwell-loop progress bar (TOP-LEFT, top row, CYAN).  Drop inside a wait/poll
 * loop.  Frozen-empty = the loop never ran one iteration (stuck before the body);
 * a short stub = it ran ONCE then hung (e.g. on the first hlt); a long bar = it
 * iterated many times.  Freeze-robust (length persists). */
void boot_marker_hb(void)
{
#if DEBUG_BOOT_MARKERS
    static UINT32 n = 0;
    boot_bar(&n, 6, 0x00FFFF);
#endif
}

/* Host-timer-ISR liveness bar (TOP-LEFT, second row, GREEN).  Drop at the top of
 * the timer ISR.  Frozen-empty = the timer NEVER fired (timer/interrupt dead);
 * any non-empty bar = the timer fired that many times before the machine stopped
 * — so a hang with a NON-empty green bar is a crash *after* the timer was working,
 * NOT a dead timer.  This is what disambiguates "timer never came up" from "passed
 * the timer, then crashed" even when the crash freezes the whole screen. */
void boot_marker_isr(void)
{
#if DEBUG_BOOT_MARKERS
    static UINT32 n = 0;
    boot_bar(&n, 24, 0x00FF00);
#endif
}

#if DEBUG_BOOT_MARKERS
/* 7-segment hex glyph masks, bit order a,b,c,d,e,f,g (a = LSB):
 *     aaa
 *    f   b
 *     ggg
 *    e   c
 *     ddd                                                                   */
static const UINT8 seg7_hex[16] = {
    0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07,   /* 0..7 */
    0x7F, 0x6F, 0x77, 0x7C, 0x39, 0x5E, 0x79, 0x71    /* 8..F */
};

static void fb_fill_rect(UINT32 x, UINT32 y, UINT32 w, UINT32 h, UINT32 c)
{
    if (x >= fb.width || y >= fb.height) return;
    if (x + w > fb.width)  w = fb.width  - x;
    if (y + h > fb.height) h = fb.height - y;
    for (UINT32 yy = y; yy < y + h; yy++) {
        UINT32 *row = fb.base + (UINTN)yy * fb.pixels_per_line;
        for (UINT32 xx = x; xx < x + w; xx++) row[xx] = c;
    }
}

/* Draw one 7-segment hex digit at (ox,oy). */
static void seg7_draw(UINT32 ox, UINT32 oy, UINT8 m, UINT32 c)
{
    const UINT32 W = 12, H = 22, T = 3, HM = H / 2;
    if (m & 0x01) fb_fill_rect(ox + T,     oy,             W - 2*T, T,   c);  /* a */
    if (m & 0x02) fb_fill_rect(ox + W - T, oy,             T,       HM,  c);  /* b */
    if (m & 0x04) fb_fill_rect(ox + W - T, oy + HM,        T,       HM,  c);  /* c */
    if (m & 0x08) fb_fill_rect(ox + T,     oy + H - T,     W - 2*T, T,   c);  /* d */
    if (m & 0x10) fb_fill_rect(ox,         oy + HM,        T,       HM,  c);  /* e */
    if (m & 0x20) fb_fill_rect(ox,         oy,             T,       HM,  c);  /* f */
    if (m & 0x40) fb_fill_rect(ox + T,     oy + HM - T/2,  W - 2*T, T,   c);  /* g */
}
#endif

/* Render a 64-bit value as 16 hex digits (7-segment, MSB-first) at the left edge,
 * row top = y0.  For reading a value off the screen when serial is unreachable
 * (bare-metal hang).  Each cell is cleared first so a changing value updates
 * cleanly; a freeze leaves the last value on screen.  No-op unless DEBUG_BOOT_MARKERS. */
void boot_marker_hex(UINT64 val, UINT32 y0, UINT32 color)
{
#if DEBUG_BOOT_MARKERS
    if (!fb.initialized || !fb.base || fb.width < 280 || fb.height < y0 + 24) return;
    UINT32 c  = fb_color_to_hw(color);
    UINT32 bg = fb_color_to_hw(0x000000);
    const UINT32 cellw = 16;                  /* 12px digit + 4px gap */
    UINT32 x = 6;
    for (int i = 15; i >= 0; i--) {
        UINT32 nib = (UINT32)((val >> (i * 4)) & 0xF);
        fb_fill_rect(x, y0, cellw, 24, bg);   /* clear stale segments */
        seg7_draw(x, y0, seg7_hex[nib], c);
        x += cellw;
    }
#else
    (void)val; (void)y0; (void)color;
#endif
}

/* Liveness FLICKER: a block in the TOP-RIGHT corner whose color cycles each call.
 * Drop in the host timer ISR — while you watch, a blinking block means the timer
 * is firing RIGHT NOW (so a "frozen" screen is a busy/hlt loop with IRQs alive,
 * not a hard CPU hang); a solid block means interrupts stopped.  Complements the
 * top-left green count bar (which persists through a freeze). */
void boot_marker_alive(void)
{
#if DEBUG_BOOT_MARKERS
    if (!fb.initialized || !fb.base || fb.width < 64 || fb.height < 64) return;
    static UINT32 tick = 0;
    static const UINT32 pal[6] = { 0xFF0000, 0xFFFF00, 0x00FF00, 0x00FFFF, 0x4080FF, 0xFF00FF };
    UINT32 c = fb_color_to_hw(pal[tick % 6]); tick++;
    const UINT32 sz = 24, pad = 6;
    UINT32 x0 = fb.width - sz - pad, y0 = pad;        /* TOP-right corner */
    for (UINT32 y = y0; y < y0 + sz; y++) {
        UINT32 *row = fb.base + (UINTN)y * fb.pixels_per_line;
        for (UINT32 x = x0; x < x0 + sz; x++) row[x] = c;
    }
#endif
}

/* VM-exit progress bar (BOTTOM-LEFT, orange) — grows once per vcpu_run iteration.
 * Frozen-empty = the run loop never iterated; a long bar = the guest is taking
 * exits (executing / looping), not hung in a single VMRUN.  Freeze-robust. */
void boot_marker_vmexit(void)
{
#if DEBUG_BOOT_MARKERS
    static UINT32 n = 0;
    if (!fb.initialized || !fb.base || fb.height < 80) return;
    boot_bar(&n, fb.height - 30, 0xFF8000);
#endif
}

/* ================================================================== */
/* Write-Combining optimization for GOP framebuffer                    */
/* ================================================================== */

/*
 * MTRR memory type for Write-Combining.
 * WC allows the CPU to batch writes and send them as burst transfers,
 * which is dramatically faster for MMIO framebuffers than UC (default).
 */
#define MTRR_MEMTYPE_WC     1

#define MSR_MTRRcap_        0x000000FE
#define MSR_MTRRphysBase_(n) (0x200 + 2 * (n))
#define MSR_MTRRphysMask_(n) (0x200 + 2 * (n) + 1)

static inline UINT64 fb_rdmsr(UINT32 msr)
{
    UINT32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((UINT64)hi << 32) | lo;
}

static inline void fb_wrmsr(UINT32 msr, UINT64 val)
{
    __asm__ volatile("wrmsr" :: "c"(msr),
                     "a"((UINT32)val), "d"((UINT32)(val >> 32)));
}

/*
 * Round up to the next power of 2 that is >= size.
 * MTRR ranges must be power-of-2 aligned and sized.
 */
static UINT64 round_up_pow2(UINT64 size)
{
    if (size == 0) return 0;
    size--;
    size |= size >> 1;
    size |= size >> 2;
    size |= size >> 4;
    size |= size >> 8;
    size |= size >> 16;
    size |= size >> 32;
    return size + 1;
}


