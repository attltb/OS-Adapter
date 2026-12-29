/*
 * mesapt_exec.h — X2 Mesa GL PT: the OpenGL executor (mesapt_exec.c · qemu-3dfx's mesapt_mm.c without QEMU) and its
 * context backend (mesapt_cntx.c · EGL).  Every call here is on the OpenGL thread (glidept.c) — it owns the context.
 */
#ifndef MESAPT_EXEC_H
#define MESAPT_EXEC_H
#include <stddef.h>
#include <stdint.h>
/* OSA §mpt-rate — the read-back a map does before it hands the buffer out: [0] invalidate · [1] unsynchronized · [2] the rest */
typedef struct { uint64_t n, bytes, wait_ns, copy_ns; } bufo_stat_t;
extern bufo_stat_t g_bufo_stat[3];

void     mesapt_exec_attach(uint8_t *fifo, uint8_t *fbtm);    /* BAR2 + SPEC §8 offsets */
int      mesapt_exec_loaded(void);                           /* a guest OPENGL32.DLL is loaded (0xFBC) */
int      mesapt_exec_context(void);                          /* a context is current */
void     mesapt_exec_tick(void);                             /* between calls — the display timer */
/* qemu-3dfx's register file: 0xFC0 call · 0xFBC DLL load/unload · 0xFB8 window ready · 0xFxx wgl* (MESAGL_MAGIC) */
void     mesapt_write(uint32_t reg, uint32_t val);
uint32_t mesapt_read(uint32_t reg);

/* mesapt_cntx.c — what the backend tells the display side (glidept.c) */
typedef struct {
    void (*shown)(int on);           /* the OpenGL picture replaces the VGA (a context is drawing) or not */
    void (*swapped)(void);           /* wglSwapBuffers ran — the back buffer was a new frame */
    void (*screen)(int *w, int *h);  /* the guest's display mode now — the size of the default framebuffer */
    uint64_t (*vga_mode)(void);      /* §pt-hold — the VGA's settled display mode (a signature: changes when the guest
                                      * sets another mode) */
    /* §win — a program in the desktop's mode (a window): the frame goes to the guest instead of over the VGA */
    int  (*client_full)(void);       /* §win-full — that window is in front and covers the screen (NULL = never asked) */
    void (*client)(int *w, int *h);  /* the drawing window's client area (the guest says it at each swap · flush) */
    uint8_t *(*wframe)(size_t *cap); /* where the frame goes: bottom row first, BGRX, w × 4 a row (a bottom-up DIB) */
    void (*wframe_ready)(int w, int h);
} mesapt_cntx_ops_t;
void mesapt_cntx_set_ops(const mesapt_cntx_ops_t *ops);
/* the display side (any thread): copy the newest frame (XRGB, top row first, at most maxw × maxh) — 0 = none yet;
 * *w · *h = what was copied.  Taking a frame lets the next wglSwapBuffers read the surface out again. */
int  mesapt_cntx_read_front(uint32_t *dst, int pitch_px, int maxw, int maxh, int *w, int *h);
void mesapt_cntx_tick(void);
extern uint64_t mesapt_read_ns, mesapt_out_ns;   /* MESAPT_TRACE */
int  MGLFlushFront(void);              /* glFlush · glFinish present a front-buffer program (mesapt_cntx.c) */         /* between calls — the deferred «VGA back» */

#endif
