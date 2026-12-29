/* The handful of 86Box host services the Voodoo core uses.  Implemented in voodoo_host.c. */
#ifndef OSA_VOODOO_SHIM_H
#define OSA_VOODOO_SHIM_H
#include <stdint.h>
#include <stddef.h>
/* as 86box.h on x86-64, except the read-modify-writes: 86Box takes ++/-- on a volatile int for
 * atomic, which it is not (a load, an add and a store) — the CPU thread queuing LFB writes and the
 * FIFO thread retiring them race on pending_fb_writes_buf, which drifted to -44 within seconds
 * (DH4PK V2-SLI).  §lfb-skip below trusts those counts, so they are made atomic here. */
#define ATOMIC_INT volatile int
#define ATOMIC_UINT volatile uint32_t
#define ATOMIC_DOUBLE volatile double
#define ATOMIC_LOAD(var) (var)
#define ATOMIC_STORE(var, val) ((var) = (val))
#define ATOMIC_INC(var) __atomic_add_fetch(&(var), 1, __ATOMIC_SEQ_CST)
#define ATOMIC_DEC(var) __atomic_sub_fetch(&(var), 1, __ATOMIC_SEQ_CST)
#define ATOMIC_ADD(var, val) __atomic_add_fetch(&(var), (val), __ATOMIC_SEQ_CST)
#define ATOMIC_SUB(var, val) __atomic_sub_fetch(&(var), (val), __ATOMIC_SEQ_CST)
#define ATOMIC_DOUBLE_ADD(var, val) ((var) += (val))
#define LIKELY(x)   __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#define ABS(x) ((x) > 0 ? (x) : -(x))
#define UNUSED(x) x
#define fallthrough __attribute__((fallthrough))

typedef struct thread_s thread_t;
typedef struct event_s  event_t;
typedef struct mutex_s  mutex_t;
thread_t *thread_create(void (*fn)(void *), void *arg);
int       thread_wait(thread_t *t);
event_t  *thread_create_event(void);
void      thread_set_event(event_t *e);
void      thread_reset_event(event_t *e);
int       thread_wait_event(event_t *e, int timeout_ms);
void      thread_destroy_event(event_t *e);
mutex_t  *thread_create_mutex(void);
int       thread_wait_mutex(mutex_t *m);
int       thread_release_mutex(mutex_t *m);
void      thread_close_mutex(mutex_t *m);

/* Timers run on a host thread: .latch in units of TIMER_USEC (µs << 32). */
typedef struct pc_timer_t { void (*cb)(void *); void *priv; uint64_t due; int enabled; } pc_timer_t;
#define TIMER_USEC (1ULL << 32)
extern double cpuclock;              /* 1e6: one «cycle» is a microsecond */
extern volatile unsigned long voodoo_host_swaps; /* buffer swaps done, all cards */
void *plat_mmap(size_t size, uint8_t executable);
void  plat_munmap(void *ptr, size_t size);
extern uint64_t tsc;                 /* now, µs */
void     timer_add(pc_timer_t *t, void (*cb)(void *), void *priv, int start);
void     timer_advance_u64(pc_timer_t *t, uint64_t d);
void     timer_set_delay_u64(pc_timer_t *t, uint64_t d);
void     timer_disable(pc_timer_t *t);
int      timer_is_enabled(pc_timer_t *t);
uint64_t timer_get_ts_int(pc_timer_t *t);

typedef struct mem_mapping_t {
    uint16_t (*rw)(uint32_t, void *);
    uint32_t (*rl)(uint32_t, void *);
    void     (*ww)(uint32_t, uint16_t, void *);
    void     (*wl)(uint32_t, uint32_t, void *);
    void     *priv;
    int      handle;
    uint32_t base;
} mem_mapping_t;
#define MEM_MAPPING_EXTERNAL 0
void mem_mapping_add(mem_mapping_t *m, uint32_t base, uint32_t size,
                     uint8_t (*rb)(uint32_t, void *), uint16_t (*rw)(uint32_t, void *), uint32_t (*rl)(uint32_t, void *),
                     void (*wb)(uint32_t, uint8_t, void *), void (*ww)(uint32_t, uint16_t, void *), void (*wl)(uint32_t, uint32_t, void *),
                     uint8_t *exec, uint32_t flags, void *priv);
void mem_mapping_set_addr(mem_mapping_t *m, uint32_t base, uint32_t size);
void mem_mapping_disable(mem_mapping_t *m);
uint32_t mem_readl_phys(uint32_t a);                               /* voodoo_host.c — CMDFIFO in AGP memory */
void     dma_bm_read(uint32_t a, uint8_t *d, uint32_t n, int s);  /* voodoo_host.c — agpMoveCMD */

#define PCI_ADD_NORMAL 0
void pci_add_card(int kind, uint8_t (*rd)(int, int, int, void *), void (*wr)(int, int, int, uint8_t, void *), void *priv, uint8_t *slot);

typedef struct device_config_t device_config_t;
typedef struct device_t {
    const char *name, *internal_name;
    uint32_t flags;
    uintptr_t local;
    void *(*init)(const struct device_t *);
    void (*close)(void *);
    void (*reset)(void *);
    int  (*available)(void);
    void (*speed_changed)(void *);
    void (*force_redraw)(void *);
    const device_config_t *config;
} device_t;
#define DEVICE_PCI 0
int device_get_config_int(const char *name);

typedef struct bitmap_s { uint32_t **line; } bitmap_t;
typedef struct monitor_t { int mon_overscan_x, mon_overscan_y; bitmap_t *target_buffer; int mon_renderedframes; } monitor_t;
extern monitor_t monitors[1];
typedef struct svga_t { int override; monitor_t *monitor; } svga_t;
/* 86Box video.h — the «changed this frame» mark the Banshee blitter stores into changedvram[].
 * Our renderer walks VRAM every frame (no dirty pages), so only the value's existence matters. */
#define changeframecount 2
svga_t *svga_get_pri(void);
void    svga_set_override(svga_t *s, int on);
void    svga_recalctimings(svga_t *s);
void    svga_doblit(int w, int h, svga_t *s);
void    video_wait_for_buffer_monitor(int i);
extern int cycles;
extern int pci_burst_time, pci_nonburst_time;

uint64_t plat_timer_read(void);
void     plat_delay_ms(uint32_t ms);
void     pclog(const char *f, ...);
void     pclog_ex(const char *f, va_list ap);
void     fatal(const char *f, ...);
#endif
