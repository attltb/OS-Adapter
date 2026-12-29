/*
 * glidept_exec.h — X2 G3: the Glide pass-through executor (glidept_exec.c · qemu-3dfx's glidept_mm.c without QEMU) and
 * its window glue (glidept_wnd.c).  Every call here is on the Glide thread (glidept.c) — it owns the GL context.
 */
#ifndef GLIDEPT_EXEC_H
#define GLIDEPT_EXEC_H
#include <stdint.h>

void     glidept_exec_attach(uint8_t *fifo, uint8_t *shlfb);   /* BAR2 + SPEC §2 offsets */
int      glidept_exec_loaded(void);                            /* a guest DLL is loaded (0xFBC) */
/* qemu-3dfx's register file (SPEC §3): 0xFC0 call · 0xFBC DLL load/unload · 0xFB8 window state · 0xFB0 file buffer */
void     glidept_write(uint32_t reg, uint32_t val);
uint32_t glidept_read(uint32_t reg);

/* glidept_wnd.c — what the executor tells the display side */
typedef struct {
    int  (*read_front)(void *dst, int pitch, int *w, int *h);  /* osaGlideReadFront — NULL until the library is in */
    void (*shown)(int on);           /* the 3D picture replaces the VGA (grSstWinOpen · passthru) or not */
    void (*swapped)(void);           /* a grBufferSwap ran — the front buffer is a new frame */
} glidept_wnd_ops_t;
void glidept_wnd_set_ops(const glidept_wnd_ops_t *ops);
int  glidept_wnd_fbram(void);        /* SPEC §5 — the frame buffer MB the library reports (2 · 4) */

#endif
