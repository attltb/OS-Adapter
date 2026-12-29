#ifndef TOOLS_DEBUG_PRINTF_H
#define TOOLS_DEBUG_PRINTF_H

#include <efi.h>
#include "config.h"
#include "../va_w64.h"

/*
 * tools/debug/debug_printf.h — class-gated, atomic, time-frozen logging.
 *
 * Differs from serial_printf in three ways:
 *   1. Compiled out entirely when DEBUG_MODE == 0 (args are not evaluated).
 *   2. Tagged with a class id; output happens only when
 *      dbg_class_enabled[cls] is non-zero.  Toggle at runtime via
 *      debug_class_set(); set defaults in debug_printf.c.
 *   3. Wrapped in (lock_acquire + tsc_pause_begin) /
 *      (tsc_pause_end + lock_release) so the call is atomic w.r.t.
 *      interrupts AND tsc_now() is frozen for its duration — guest
 *      timers and device emulation keyed off tsc_now() do not advance
 *      over the ~ms-scale serial drain (~87 µs/byte at 115200 baud).
 *
 * To add a class: append before DBG_CLS_COUNT here, then add matching
 * name + default in debug_printf.c.
 */

typedef enum {
    DBG_CLS_GENERIC = 0,
    DBG_CLS_KBD,
    DBG_CLS_VGA,
    DBG_CLS_DISK,
    DBG_CLS_PIT,
    DBG_CLS_PCI,
    DBG_CLS_USB,
    DBG_CLS_BIOS,
    DBG_CLS_VCPU,
    DBG_CLS_PIC,
    DBG_CLS_CMOS,
    DBG_CLS_DMA,
    DBG_CLS_I8042,
    DBG_CLS_SB16,
    DBG_CLS_DAC,
    DBG_CLS_OPL,
    DBG_CLS_VR,
    DBG_CLS_GEOM,     /* VGA/VBE/Cirrus render-geometry + mode-set traces */
    DBG_CLS_IO,       /* EVERY guest port I/O with CS:IP — 86Box ENABLE_IO_LOG 대응 */
    DBG_CLS_PORT,     /* COM/LPT 포트 + super I/O — 86Box ENABLE_SERIAL_LOG/LPT_LOG 대응 */
    /* 장치·백엔드별 진단 — 예전의 개별 *_DIAG / *_LOG / *_TRACE env 토글 */
    DBG_CLS_DRM,      /* DRM master 획득 · page-flip 계수 (host/drm.c) */
    DBG_CLS_EVDEV,    /* 게스트로 넘긴 키 이벤트 (host/evdev.c) */
    DBG_CLS_ALSA,     /* 오디오 출력 페이싱 건강 (host/alsa.c) */
    DBG_CLS_NET,      /* 네트워크 demux·브리지 계수 (host/net_*.c) */
    DBG_CLS_IPX,      /* IPX 터널 계수 (host/net_tunnel.c) */
    DBG_CLS_OVL,      /* S3 streams 오버레이 (guest/vga/vbe_render.c) */
    DBG_CLS_S3D,      /* ViRGE 2D/3D 엔진 명령 — 새 명령 꼴마다 한 줄 (guest/vga/vbe.c) */
    DBG_CLS_RASTER,   /* 스캔라인 래스터 (guest/vga/vga_raster.c) */
    DBG_CLS_RETUNE,   /* 귀선 타이밍 재계산 (guest/vga/vga_regs.c) */
    DBG_CLS_SCROLL,   /* 시작주소·팬 쓰기/래치 (guest/vga/vga_regs.c) */
    DBG_CLS_MPU,      /* MPU-401 포트 접근마다 한 줄 (guest/sound/mpu401.c) */
    DBG_CLS_MPURATE,  /* MPU-401 초당 접근 수 — MPU 와 같이 켜지 마라(한 줄씩 찍으면 비율이 흔들린다) */
    DBG_CLS_KWEDGE,   /* i8042 입력 막힘 감시 (host/vmm_test.c) */
    DBG_CLS_IRQ0,     /* IRQ0 전달 요약 2 s 마다 (guest/pic/pic.c) — PIC 는 사건마다라 따로 */
    DBG_CLS_PITPHASE, /* CH0 control-word 쓰기가 OUT 의 어느 반주기에 떨어지나 (guest/pit/pit.c) — PIT 는 프로그래밍마다라 따로 */
    DBG_CLS_KMSG,     /* 커널 로그 덤프의 drm/fb 필터를 끈다 (host/drm.c) */
    DBG_CLS_MSR,      /* 게스트 MSR 접근 (jit/handlers.c) */
    DBG_CLS_PGFLT,    /* JIT 페이지 폴트 (jit/mmu.c) */
    DBG_CLS_KIRQ,     /* KVM 백엔드 IRQ 주입 (kvm.c) */
    DBG_CLS_KDELIV,   /* KVM 백엔드 전달 재시도 (kvm.c) */
    DBG_CLS_COUNT
} dbg_class_t;

#if DEBUG_MODE >= 1

extern UINT8 dbg_class_enabled[DBG_CLS_COUNT];

void _debug_printf_impl(dbg_class_t cls, const char *fmt, ...);
void debug_class_set(dbg_class_t cls, BOOLEAN on);

/* Case-insensitive class-name → id (e.g. "OPL" → DBG_CLS_OPL); -1 if unknown.
 * Used by the debug console's `log <name> on|off` command. */
int  debug_class_by_name(const char *name);

/* Class id → display name (NULL if out of range), and current enabled state.
 * For the console's `log` vector listing. */
const char *debug_class_name(int idx);
int         debug_class_is_on(int idx);

/* Inline class check keeps the disabled path to a single byte load. */
#define debug_printf(cls, ...)                                  \
    do {                                                        \
        if (dbg_class_enabled[(cls)])                           \
            _debug_printf_impl((cls), OSA_VA_W64(__VA_ARGS__)); \
    } while (0)

#else

#define debug_printf(cls, ...)        ((void)0)
#define debug_class_set(cls, on)      ((void)0)
#define debug_class_by_name(name)     (-1)
#define debug_class_name(idx)         ((const char *)0)
#define debug_class_is_on(idx)        (0)

#endif /* DEBUG_MODE >= 1 */

#endif /* TOOLS_DEBUG_PRINTF_H */
