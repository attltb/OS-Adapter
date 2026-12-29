/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Implement I/O ports and their operations.
 *
 * Authors: Sarah Walker, <https://pcem-emulator.co.uk/>
 *          Miran Grca, <mgrca8@gmail.com>
 *          Fred N. van Kempen, <decwiz@yahoo.com>
 *
 *          Copyright 2008-2019 Sarah Walker.
 *          Copyright 2016-2025 Miran Grca.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/io.h>
#include <86box/timer.h>
#include "cpu.h"
#include "x86.h"
#include <86box/m_amstrad.h>
#include <86box/pci.h>

#define NPORTS 65536 /* PC/AT supports 64K ports */

typedef struct _io_ {
    uint8_t (*inb)(uint16_t port, void *priv);
    uint16_t (*inw)(uint16_t port, void *priv);
    uint32_t (*inl)(uint16_t port, void *priv);

    void (*outb)(uint16_t port, uint8_t val, void *priv);
    void (*outw)(uint16_t port, uint16_t val, void *priv);
    void (*outl)(uint16_t port, uint32_t val, void *priv);

    void *priv;

    struct _io_ *prev, *next;
} io_t;

typedef struct io_trap_s {
    uint8_t   enable;
    uint16_t  base;
    uint16_t  size;
    void    (*func)(uint16_t size, uint16_t port, uint8_t write, uint8_t val, void *priv);
    void     *priv;
} io_trap_t;

uint8_t initialized = 0;
io_t   *io[NPORTS];
io_t   *io_last[NPORTS];

/* ★OS-Adapter: 포트 스트림을 우리 축과 줄단위로 대조하기 위한 스위치.
 * 빌드에서 켜 두되(호출부가 살아 있어야 한다) 런타임 기본은 OFF —
 * `OSA86_IOLOG=1` 로 무장한다.  우리 축의 짝은 `KVM_DBG_CLASSES=IO` 이고
 * 출력 형식이 서로 맞춰져 있다(io_log 의 `[CS:PC] in b(port) = val`). */
/* §gr-write-ring (OS-Adapter) — GC index/data WRITES pushed into the same ring
 * the GC reads go into (vid_cl54xx.c osa_rd_push), dumped at the GR0B<-2e
 * landmark.  ★Hooked at the PORT layer, not in the card: our axis is missing a
 * bank-register write the oracle makes, and "the guest never issued it" vs "the
 * receiver dropped it" can only be told apart upstream of the card. */
extern void osa_rd_push(char k, uint32_t a, uint32_t v);
static void osa_vgap(uint16_t port, uint32_t val, int is_in)
{
    /* Mirror of our ioport.c widened ring: CRTC extension + hidden DAC. */
    if (port == 0x3c6 || port == 0x3c2 || port == 0x3c3 ||
        port == 0x3cc || port == 0x3d4 || port == 0x3d5)
        osa_rd_push(is_in ? 'R' : 'W', (uint32_t) port << 8, val & 0xff);
}

static void osa_gcw(uint16_t port, uint32_t val, int wide)
{
    if (port != 0x3ce && port != 0x3cf)
        return;
    if (wide && port == 0x3ce) {                 /* word OUT = index + data */
        osa_rd_push('o', 0x3ce00u, val & 0xff);
        osa_rd_push('o', 0x3cf00u, (val >> 8) & 0xff);
    } else
        osa_rd_push('o', (uint32_t) port << 8, val & 0xff);
}

#ifndef ENABLE_IO_LOG
#    define ENABLE_IO_LOG 0
#endif

#ifdef ENABLE_IO_LOG
uint8_t io_do_log = ENABLE_IO_LOG;

static void
io_log(const char *fmt, ...)
{
    va_list ap;

    if (io_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define io_log(fmt, ...)
#endif

void
io_init(void)
{
#ifdef ENABLE_IO_LOG
    {
        const char *e = getenv("OSA86_IOLOG");
        io_do_log = (uint8_t) (e ? atoi(e) : 0);
    }
#endif

    io_t *p;
    io_t *q;

    if (!initialized) {
        for (uint32_t c = 0; c < NPORTS; c++)
            io[c] = io_last[c] = NULL;
        initialized = 1;
    }

    for (uint32_t c = 0; c < NPORTS; c++) {
        if (io_last[c]) {
            /* Port c has at least one handler. */
            p = io_last[c];
            /* After this loop, p will have the pointer to the first handler. */
            while (p) {
                q = p->prev;
                free(p);
                p = q;
            }
            p = NULL;
        }

        /* io[c] should be NULL. */
        io[c] = io_last[c] = NULL;
    }
}

void
io_sethandler_common(uint16_t base, uint16_t size,
                     uint8_t (*inb)(uint16_t port, void *priv),
                     uint16_t (*inw)(uint16_t port, void *priv),
                     uint32_t (*inl)(uint16_t port, void *priv),
                     void (*outb)(uint16_t port, uint8_t val, void *priv),
                     void (*outw)(uint16_t port, uint16_t val, void *priv),
                     void (*outl)(uint16_t port, uint32_t val, void *priv),
                     void *priv, uint8_t step)
{
    io_t *p;
    io_t *q = NULL;

    for (uint32_t c = 0; c < size; c += step) {
        p = io_last[base + c];
        q = (io_t *) calloc(1, sizeof(io_t));
        if (p) {
            p->next = q;
            q->prev = p;
        } else {
            io[base + c] = q;
            q->prev      = NULL;
        }

        q->inb = inb;
        q->inw = inw;
        q->inl = inl;

        q->outb = outb;
        q->outw = outw;
        q->outl = outl;

        q->priv = priv;
        q->next = NULL;

        io_last[base + c] = q;

        q = NULL;
    }
}

void
io_removehandler_common(uint16_t base, uint16_t size,
                        uint8_t (*inb)(uint16_t port, void *priv),
                        uint16_t (*inw)(uint16_t port, void *priv),
                        uint32_t (*inl)(uint16_t port, void *priv),
                        void (*outb)(uint16_t port, uint8_t val, void *priv),
                        void (*outw)(uint16_t port, uint16_t val, void *priv),
                        void (*outl)(uint16_t port, uint32_t val, void *priv),
                        void *priv, uint8_t step)
{
    io_t *p;
    io_t *q;

    for (uint32_t c = 0; c < size; c += step) {
        p = io[base + c];
        if (!p)
            continue;
        while (p) {
            q = p->next;
            if ((p->inb == inb) && (p->inw == inw) && (p->inl == inl) && (p->outb == outb) && (p->outw == outw) && (p->outl == outl) && (p->priv == priv)) {
                if (p->prev)
                    p->prev->next = p->next;
                else
                    io[base + c] = p->next;
                if (p->next)
                    p->next->prev = p->prev;
                else
                    io_last[base + c] = p->prev;
                free(p);
                p = NULL;
                break;
            }
            p = q;
        }
    }
}

void
io_handler_common(uint8_t set, uint16_t base, uint16_t size,
                  uint8_t (*inb)(uint16_t port, void *priv),
                  uint16_t (*inw)(uint16_t port, void *priv),
                  uint32_t (*inl)(uint16_t port, void *priv),
                  void (*outb)(uint16_t port, uint8_t val, void *priv),
                  void (*outw)(uint16_t port, uint16_t val, void *priv),
                  void (*outl)(uint16_t port, uint32_t val, void *priv),
                  void *priv, uint8_t step)
{
    if (set)
        io_sethandler_common(base, size, inb, inw, inl, outb, outw, outl, priv, step);
    else
        io_removehandler_common(base, size, inb, inw, inl, outb, outw, outl, priv, step);
}

void
io_sethandler(uint16_t base, uint16_t size,
              uint8_t (*inb)(uint16_t port, void *priv),
              uint16_t (*inw)(uint16_t port, void *priv),
              uint32_t (*inl)(uint16_t port, void *priv),
              void (*outb)(uint16_t port, uint8_t val, void *priv),
              void (*outw)(uint16_t port, uint16_t val, void *priv),
              void (*outl)(uint16_t port, uint32_t val, void *priv),
              void *priv)
{
    io_sethandler_common(base, size, inb, inw, inl, outb, outw, outl, priv, 1);
}

void
io_removehandler(uint16_t base, uint16_t size,
                 uint8_t (*inb)(uint16_t port, void *priv),
                 uint16_t (*inw)(uint16_t port, void *priv),
                 uint32_t (*inl)(uint16_t port, void *priv),
                 void (*outb)(uint16_t port, uint8_t val, void *priv),
                 void (*outw)(uint16_t port, uint16_t val, void *priv),
                 void (*outl)(uint16_t port, uint32_t val, void *priv),
                 void *priv)
{
    io_removehandler_common(base, size, inb, inw, inl, outb, outw, outl, priv, 1);
}

void
io_handler(uint8_t set, uint16_t base, uint16_t size,
           uint8_t (*inb)(uint16_t port, void *priv),
           uint16_t (*inw)(uint16_t port, void *priv),
           uint32_t (*inl)(uint16_t port, void *priv),
           void (*outb)(uint16_t port, uint8_t val, void *priv),
           void (*outw)(uint16_t port, uint16_t val, void *priv),
           void (*outl)(uint16_t port, uint32_t val, void *priv),
           void *priv)
{
    io_handler_common(set, base, size, inb, inw, inl, outb, outw, outl, priv, 1);
}

void
io_sethandler_interleaved(uint16_t base, uint16_t size,
                          uint8_t (*inb)(uint16_t port, void *priv),
                          uint16_t (*inw)(uint16_t port, void *priv),
                          uint32_t (*inl)(uint16_t port, void *priv),
                          void (*outb)(uint16_t port, uint8_t val, void *priv),
                          void (*outw)(uint16_t port, uint16_t val, void *priv),
                          void (*outl)(uint16_t port, uint32_t val, void *priv),
                          void *priv)
{
    io_sethandler_common(base, size, inb, inw, inl, outb, outw, outl, priv, 2);
}

void
io_removehandler_interleaved(uint16_t base, uint16_t size,
                             uint8_t (*inb)(uint16_t port, void *priv),
                             uint16_t (*inw)(uint16_t port, void *priv),
                             uint32_t (*inl)(uint16_t port, void *priv),
                             void (*outb)(uint16_t port, uint8_t val, void *priv),
                             void (*outw)(uint16_t port, uint16_t val, void *priv),
                             void (*outl)(uint16_t port, uint32_t val, void *priv),
                             void *priv)
{
    io_removehandler_common(base, size, inb, inw, inl, outb, outw, outl, priv, 2);
}

void
io_handler_interleaved(uint8_t set, uint16_t base, uint16_t size,
                       uint8_t (*inb)(uint16_t port, void *priv),
                       uint16_t (*inw)(uint16_t port, void *priv),
                       uint32_t (*inl)(uint16_t port, void *priv),
                       void (*outb)(uint16_t port, uint8_t val, void *priv),
                       void (*outw)(uint16_t port, uint16_t val, void *priv),
                       void (*outl)(uint16_t port, uint32_t val, void *priv),
                       void *priv)
{
    io_handler_common(set, base, size, inb, inw, inl, outb, outw, outl, priv, 2);
}

#ifdef USE_DEBUG_REGS_486
extern int trap;
/* Set trap for I/O address breakpoints. */
void
io_debug_check_addr(uint16_t port)
{
    uint8_t set_trap = 0;

    if (!(dr[7] & 0xFF))
        return;
    
    if (!(cr4 & 0x8))
        return; /* No I/O debug trap. */

    for (uint8_t i = 0; i < 4; i++) {
        uint16_t dr_addr = dr[i] & 0xFFFF;
        uint8_t  breakpoint_enabled = !!(dr[7] & (0x3 << (2 * i)));
        int len_type_pair = ((dr[7] >> 16) & (0xF << (4 * i))) >> (4 * i);
        if (!breakpoint_enabled)
            continue;
        if ((len_type_pair & 3) != 2)
            continue;
        
        switch ((len_type_pair >> 2) & 3) {
            case 0x00:
                if (dr_addr == port) {
                    set_trap = 1;
                    dr[6] |= (1 << i);
                }
                break;
            case 0x01:
                if ((dr_addr & ~1) == port || ((dr_addr & ~1) + 1) == (port + 1)) {
                    set_trap = 1;
                    dr[6] |= (1 << i);
                }
                break;
            case 0x03:
                dr_addr &= ~3;
                if (port >= dr_addr && port < (dr_addr + 4)) {
                    set_trap = 1;
                    dr[6] |= (1 << i);
                }
                break;
        }
    }
    if (set_trap)
        trap |= 4;
}
#endif

/* §osa-stat (OS-Adapter) — 축 대조용 «싼» 계수기.  IOLOG 는 접근마다 한 줄이라
 * 초당 수십만 폴을 내는 데모(Second Reality COMAN 의 귀선 정렬 루프)에서는 쓸 수
 * 없다.  여기서는 우리 축의 [flip]/[pace] 와 같은 두 수치만 센다:
 *   · 0x3DA 읽기 수      = 귀선 폴 부하
 *   · CR0C 데이터 쓰기 수 = 실제로 내보낸 프레임(더블버퍼 start address 전환)
 * 초당 한 줄.  OSA86_STAT=1 로 켠다(기본 꺼짐 = 정본 동작 불변). */
#include <time.h>
static uint64_t osa_st_3da, osa_st_flip, osa_st_t0, osa_st_dsp, osa_st_dma;
static uint8_t  osa_st_crtc_idx, osa_st_on = 2;
void osa_stat_flip(void);          /* 장치(vid_cl54xx.c)에서 부른다 */
static void osa_stat_tick(uint16_t port, uint32_t val, int is_in);
void osa_stat_flip(void) { osa_st_flip++; osa_stat_tick(0xFFFF, 0, 0); }
static void osa_stat_tick(uint16_t port, uint32_t val, int is_in)
{
    if (osa_st_on == 2) {
        const char *e = getenv("OSA86_STAT");
        osa_st_on = (uint8_t) (e && atoi(e) ? 1 : 0);
    }
    if (!osa_st_on)
        return;
    if (is_in) {
        if (port == 0x3DA || port == 0x3BA) osa_st_3da++;
    } else if (is_in == 2) {
        /* ★워드 OUT — `mov dx,3d4h / mov ax,0c0ch / out dx,ax` 는 VGA CRTC 를 쓰는
         * 흔한 관용구다.  바이트 경로에만 훅을 걸었더니 플립이 «0» 으로 나왔다
         * (화면은 멀쩡히 애니메이션 중이었다).  index 는 하위 바이트. */
        if ((port == 0x3D4 || port == 0x3B4) && (val & 0xFF) == 0x0C) osa_st_flip++;
        else return;
    } else if (port >= 0x220 && port <= 0x22F) {
        /* §osa-stat — SB16 DSP 접근.  스냅샷 그래프트 뒤 오디오 사슬이 살아 있는지:
         * 단발 DMA 는 «블록 끝 → IRQ → 게스트가 다음 블록» 으로 이어져야 하므로,
         * 이 수가 0 이면 게스트가 더 이상 DSP 를 먹이지 않는다는 뜻이다. */
        osa_st_dsp++;
    } else if (port <= 0x0F || (port >= 0xC0 && port <= 0xDF)) {
        osa_st_dma++;                       /* 8237 DMA 컨트롤러 접근 */
    } else if (port == 0xFFFF) {
        /* 장치에서 온 flip 통지 — 아래 보고 블록으로 바로 간다 */
    } else {
        if (port == 0x3D4 || port == 0x3B4) osa_st_crtc_idx = (uint8_t) val;
        else if ((port == 0x3D5 || port == 0x3B5) && osa_st_crtc_idx == 0x0C) osa_st_flip++;
        else return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t) ts.tv_sec * 1000000ull + ts.tv_nsec / 1000;
    if (!osa_st_t0) { osa_st_t0 = now; return; }
    if (now - osa_st_t0 < 1000000ull)
        return;
    uint64_t dt = now - osa_st_t0;
    fprintf(stderr, "[osa-stat] 3DA %llu/s  플립 %llu/s  SB16 %llu/s  DMA %llu/s\n",
            (unsigned long long) (osa_st_3da * 1000000ull / dt),
            (unsigned long long) (osa_st_flip * 1000000ull / dt),
            (unsigned long long) (osa_st_dsp * 1000000ull / dt),
            (unsigned long long) (osa_st_dma * 1000000ull / dt));
    fflush(stderr);
    osa_st_3da = osa_st_flip = osa_st_dsp = osa_st_dma = 0;
    osa_st_t0 = now;
}

uint8_t
inb(uint16_t port)
{
    uint8_t ret = 0xff;
    io_t   *p;
    io_t   *q;
    uint8_t found  = 0;
#ifdef ENABLE_IO_LOG
    uint8_t qfound = 0;
#endif

    osa_stat_tick(port, 0, 1);
    io_port = port;

#ifdef USE_DEBUG_REGS_486
    io_debug_check_addr(port);
#endif

    if ((pci_flags & FLAG_CONFIG_IO_ON) && (port >= pci_base) && (port < (pci_base + pci_size))) {
        ret = pci_read(port, NULL);
        found = 1;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else if ((pci_flags & FLAG_CONFIG_DEV0_IO_ON) && (port >= 0xc000) && (port < 0xc100)) {
        ret = pci_read(port, NULL);
        found = 1;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else {
        p = io[port];
        while (p) {
            q = p->next;
            if (p->inb) {
                ret &= p->inb(port, p->priv);
                found |= 1;
#ifdef ENABLE_IO_LOG
                qfound++;
#endif
            }
            p = q;
        }
    }

    if (amstrad_latch & 0x80000000) {
        if (port & 0x80)
            amstrad_latch = AMSTRAD_NOLATCH | 0x80000000;
        else if (port & 0x4000)
            amstrad_latch = AMSTRAD_SW10 | 0x80000000;
        else
            amstrad_latch = AMSTRAD_SW9 | 0x80000000;
    }

    if (!found)
        OSA_CYC(5, io_delay);

    /* TriGem 486-BIOS MHz output. */
#if 0
    if (port == 0x1ed)
        ret = 0xfe;
#endif

    /* ★0x3DA 읽기는 접는다 — 수직귀선 폴이라 초당 수백만 건이고, 한 줄씩 찍으면
     * 계측이 게스트를 기어가게 만든다.  폴 횟수는 geomdump 의 osa_3da_reads 가
     * 이미 센다.
     * ★★우리 축 ioport.c 와 lockstep 이 **아니다**.  여기서 접히는 것은
     * osa_vgap() 뿐이고 아래 io_log() 는 그대로 찍는다; 우리 축은 로그 자체를
     * 접는다.  실측 2026-08-18: 한 콜드 부팅에 이쪽 4,825,435 줄 대 저쪽 0 줄. */
    if (port != 0x03DA)
        osa_vgap(port, ret, 1);
    io_log("[%04X:%08X] (%i, %i, %04i) in b(%04X) = %02X\n", CS, cpu_state.pc, in_smm, found, qfound, port, ret);

    return ret;
}

void
outb(uint16_t port, uint8_t val)
{
    io_t   *p;
    io_t   *q;
    uint8_t found  = 0;
#ifdef ENABLE_IO_LOG
    uint8_t qfound = 0;
#endif

    osa_stat_tick(port, val, 0);
    io_port = port;
    io_val  = val;

#ifdef USE_DEBUG_REGS_486
    io_debug_check_addr(port);
#endif

    if ((pci_flags & FLAG_CONFIG_IO_ON) && (port >= pci_base) && (port < (pci_base + pci_size))) {
        pci_write(port, val, NULL);
        found = 1;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else if ((pci_flags & FLAG_CONFIG_DEV0_IO_ON) && (port >= 0xc000) && (port < 0xc100)) {
        pci_write(port, val, NULL);
        found = 1;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else {
        p = io[port];
        while (p) {
            q = p->next;
            if (p->outb) {
                p->outb(port, val, p->priv);
                found |= 1;
#ifdef ENABLE_IO_LOG
                qfound++;
#endif
            }
            p = q;
        }
    }

    if (!found || (port == 0x84)) {
        OSA_CYC(5, io_delay);
#ifdef USE_DYNAREC
        if (cpu_use_dynarec && ((port == 0x84) || (port == 0xeb) || (port == 0xed)))
            update_tsc();
#endif
    }

    osa_gcw(port, val, 0);
    osa_vgap(port, val, 0);
    io_log("[%04X:%08X] (%i, %i, %04i) outb(%04X, %02X)\n", CS, cpu_state.pc, in_smm, found, qfound, port, val);

    return;
}

uint16_t
inw(uint16_t port)
{
    io_t    *p;
    io_t    *q;
    uint16_t ret    = 0xffff;
    uint8_t  found  = 0;
#ifdef ENABLE_IO_LOG
    uint8_t  qfound = 0;
#endif
    uint8_t  ret8[2];

    io_port = port;

#ifdef USE_DEBUG_REGS_486
    io_debug_check_addr(port);
#endif

    if ((pci_flags & FLAG_CONFIG_IO_ON) && (port >= pci_base) && (port < (pci_base + pci_size))) {
        ret = pci_readw(port, NULL);
        found = 2;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else if ((pci_flags & FLAG_CONFIG_DEV0_IO_ON) && (port >= 0xc000) && (port < 0xc100)) {
        ret = pci_readw(port, NULL);
        found = 2;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else {
        p = io[port];
        while (p) {
            q = p->next;
            if (p->inw) {
                ret &= p->inw(port, p->priv);
                found |= 2;
#ifdef ENABLE_IO_LOG
                qfound++;
#endif
            }
            p = q;
        }

        ret8[0] = ret & 0xff;
        ret8[1] = (ret >> 8) & 0xff;
        for (uint8_t i = 0; i < 2; i++) {
            p = io[(port + i) & 0xffff];
            while (p) {
                q = p->next;
                if (p->inb && !p->inw) {
                    ret8[i] &= p->inb(port + i, p->priv);
                    found |= 1;
#ifdef ENABLE_IO_LOG
                    qfound++;
#endif
                }
                p = q;
            }
        }
        ret = (ret8[1] << 8) | ret8[0];
    }

    if (amstrad_latch & 0x80000000) {
        if (port & 0x80)
            amstrad_latch = AMSTRAD_NOLATCH | 0x80000000;
        else if (port & 0x4000)
            amstrad_latch = AMSTRAD_SW10 | 0x80000000;
        else
            amstrad_latch = AMSTRAD_SW9 | 0x80000000;
    }

    if (!found)
        OSA_CYC(5, io_delay);

    io_log("[%04X:%08X] (%i, %i, %04i) in w(%04X) = %04X\n", CS, cpu_state.pc, in_smm, found, qfound, port, ret);

    return ret;
}

void
outw(uint16_t port, uint16_t val)
{
    io_t   *p;
    io_t   *q;
    uint8_t found  = 0;
#ifdef ENABLE_IO_LOG
    uint8_t qfound = 0;
#endif

    osa_stat_tick(port, val, 2);
    io_port = port;
    io_val  = val;

#ifdef USE_DEBUG_REGS_486
    io_debug_check_addr(port);
#endif

    if ((pci_flags & FLAG_CONFIG_IO_ON) && (port >= pci_base) && (port < (pci_base + pci_size))) {
        pci_writew(port, val, NULL);
        found = 2;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else if ((pci_flags & FLAG_CONFIG_DEV0_IO_ON) && (port >= 0xc000) && (port < 0xc100)) {
        pci_writew(port, val, NULL);
        found = 2;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else {
        p = io[port];
        while (p) {
            q = p->next;
            if (p->outw) {
                p->outw(port, val, p->priv);
                found |= 2;
#ifdef ENABLE_IO_LOG
                qfound++;
#endif
            }
            p = q;
        }

        for (uint8_t i = 0; i < 2; i++) {
            p = io[(port + i) & 0xffff];
            while (p) {
                q = p->next;
                if (p->outb && !p->outw) {
                    p->outb(port + i, val >> (i << 3), p->priv);
                    found |= 1;
#ifdef ENABLE_IO_LOG
                    qfound++;
#endif
                }
                p = q;
            }
        }
    }

    if (!found) {
        OSA_CYC(5, io_delay);
#ifdef USE_DYNAREC
        if (cpu_use_dynarec && ((port == 0xeb) || (port == 0xed)))
            update_tsc();
#endif
    }

    osa_gcw(port, val, 1);
    io_log("[%04X:%08X] (%i, %i, %04i) outw(%04X, %04X)\n", CS, cpu_state.pc, in_smm, found, qfound, port, val);

    return;
}

uint32_t
inl(uint16_t port)
{
    io_t    *p;
    io_t    *q;
    uint32_t ret = 0xffffffff;
    uint16_t ret16[2];
    uint8_t  ret8[4];
    uint8_t  found  = 0;
#ifdef ENABLE_IO_LOG
    uint8_t  qfound = 0;
#endif

    io_port = port;

#ifdef USE_DEBUG_REGS_486
    io_debug_check_addr(port);
#endif

    if ((pci_flags & FLAG_CONFIG_IO_ON) && (port >= pci_base) && (port < (pci_base + pci_size))) {
        ret = pci_readl(port, NULL);
        found = 4;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else if ((pci_flags & FLAG_CONFIG_DEV0_IO_ON) && (port >= 0xc000) && (port < 0xc100)) {
        ret = pci_readl(port, NULL);
        found = 4;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else {
        p = io[port];
        while (p) {
            q = p->next;
            if (p->inl) {
                ret &= p->inl(port, p->priv);
                found |= 4;
#ifdef ENABLE_IO_LOG
                qfound++;
#endif
            }
            p = q;
        }

        ret16[0] = ret & 0xffff;
        ret16[1] = (ret >> 16) & 0xffff;
        p        = io[port & 0xffff];
        while (p) {
            q = p->next;
            if (p->inw && !p->inl) {
                ret16[0] &= p->inw(port, p->priv);
                found |= 2;
#ifdef ENABLE_IO_LOG
                qfound++;
#endif
            }
            p = q;
        }

        p = io[(port + 2) & 0xffff];
        while (p) {
            q = p->next;
            if (p->inw && !p->inl) {
                ret16[1] &= p->inw(port + 2, p->priv);
                found |= 2;
#ifdef ENABLE_IO_LOG
                qfound++;
#endif
            }
            p = q;
        }
        ret = (ret16[1] << 16) | ret16[0];

        ret8[0] = ret & 0xff;
        ret8[1] = (ret >> 8) & 0xff;
        ret8[2] = (ret >> 16) & 0xff;
        ret8[3] = (ret >> 24) & 0xff;
        for (uint8_t i = 0; i < 4; i++) {
            p = io[(port + i) & 0xffff];
            while (p) {
                q = p->next;
                if (p->inb && !p->inw && !p->inl) {
                    ret8[i] &= p->inb(port + i, p->priv);
                    found |= 1;
#ifdef ENABLE_IO_LOG
                    qfound++;
#endif
                }
                p = q;
            }
        }
        ret = (ret8[3] << 24) | (ret8[2] << 16) | (ret8[1] << 8) | ret8[0];
    }

    if (amstrad_latch & 0x80000000) {
        if (port & 0x80)
            amstrad_latch = AMSTRAD_NOLATCH | 0x80000000;
        else if (port & 0x4000)
            amstrad_latch = AMSTRAD_SW10 | 0x80000000;
        else
            amstrad_latch = AMSTRAD_SW9 | 0x80000000;
    }

    if (!found)
        OSA_CYC(5, io_delay);

    io_log("[%04X:%08X] (%i, %i, %04i) in l(%04X) = %08X\n", CS, cpu_state.pc, in_smm, found, qfound, port, ret);

    return ret;
}

void
outl(uint16_t port, uint32_t val)
{
    io_t   *p;
    io_t   *q;
    uint8_t found  = 0;
#ifdef ENABLE_IO_LOG
    uint8_t qfound = 0;
#endif

    io_port = port;
    io_val  = val;

#ifdef USE_DEBUG_REGS_486
    io_debug_check_addr(port);
#endif

    if ((pci_flags & FLAG_CONFIG_IO_ON) && (port >= pci_base) && (port < (pci_base + pci_size))) {
        pci_writel(port, val, NULL);
        found = 4;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else if ((pci_flags & FLAG_CONFIG_DEV0_IO_ON) && (port >= 0xc000) && (port < 0xc100)) {
        pci_writel(port, val, NULL);
        found = 4;
#ifdef ENABLE_IO_LOG
        qfound = 1;
#endif
    } else {
        p = io[port];
        if (p) {
            while (p) {
                q = p->next;
                if (p->outl) {
                    p->outl(port, val, p->priv);
                    found |= 4;
#ifdef ENABLE_IO_LOG
                    qfound++;
#endif
                }
                p = q;
            }
        }

        for (uint8_t i = 0; i < 4; i += 2) {
            p = io[(port + i) & 0xffff];
            while (p) {
                q = p->next;
                if (p->outw && !p->outl) {
                    p->outw(port + i, val >> (i << 3), p->priv);
                    found |= 2;
#ifdef ENABLE_IO_LOG
                    qfound++;
#endif
                }
                p = q;
            }
        }

        for (uint8_t i = 0; i < 4; i++) {
            p = io[(port + i) & 0xffff];
            while (p) {
                q = p->next;
                if (p->outb && !p->outw && !p->outl) {
                    p->outb(port + i, val >> (i << 3), p->priv);
                    found |= 1;
#ifdef ENABLE_IO_LOG
                    qfound++;
#endif
                }
                p = q;
            }
        }
    }

    if (!found) {
        OSA_CYC(5, io_delay);
#ifdef USE_DYNAREC
        if (cpu_use_dynarec && ((port == 0xeb) || (port == 0xed)))
            update_tsc();
#endif
    }

    io_log("[%04X:%08X] (%i, %i, %04i) outl(%04X, %08X)\n", CS, cpu_state.pc, in_smm, found, qfound, port, val);

    return;
}

static uint8_t
io_trap_readb(uint16_t port, void *priv)
{
    io_trap_t *trap = (io_trap_t *) priv;
    trap->func(1, port, 0, 0, trap->priv);
    return 0xff;
}

static uint16_t
io_trap_readw(uint16_t port, void *priv)
{
    io_trap_t *trap = (io_trap_t *) priv;
    trap->func(2, port, 0, 0, trap->priv);
    return 0xffff;
}

static uint32_t
io_trap_readl(uint16_t port, void *priv)
{
    io_trap_t *trap = (io_trap_t *) priv;
    trap->func(4, port, 0, 0, trap->priv);
    return 0xffffffff;
}

static void
io_trap_writeb(uint16_t port, uint8_t val, void *priv)
{
    io_trap_t *trap = (io_trap_t *) priv;
    trap->func(1, port, 1, val, trap->priv);
}

static void
io_trap_writew(uint16_t port, uint16_t val, void *priv)
{
    io_trap_t *trap = (io_trap_t *) priv;
    trap->func(2, port, 1, val, trap->priv);
}

static void
io_trap_writel(uint16_t port, uint32_t val, void *priv)
{
    io_trap_t *trap = (io_trap_t *) priv;
    trap->func(4, port, 1, val, trap->priv);
}

void *
io_trap_add(void (*func)(uint16_t size, uint16_t port, uint8_t write, uint8_t val, void *priv),
            void *priv)
{
    /* Instantiate new I/O trap. */
    io_trap_t *trap = (io_trap_t *) calloc(1, sizeof(io_trap_t));
    trap->enable    = 0;
    trap->base = trap->size = 0;
    trap->func              = func;
    trap->priv              = priv;

    return trap;
}

void
io_trap_remap(void *handle, uint8_t enable, uint16_t port, uint16_t size)
{
    io_trap_t *trap = (io_trap_t *) handle;
    if (!trap)
        return;

    io_log("I/O: Remapping trap from %04X-%04X (enable %d) to %04X-%04X (enable %d)\n",
           trap->base, trap->base + trap->size - 1, trap->enable, port, port + size - 1, enable);

    /* Remove old I/O mapping. */
    if (trap->enable && trap->size) {
        io_removehandler(trap->base, trap->size,
                         io_trap_readb, io_trap_readw, io_trap_readl,
                         io_trap_writeb, io_trap_writew, io_trap_writel,
                         trap);
    }

    /* Set trap enable flag, base address and size. */
    trap->enable = !!enable;
    trap->base   = port;
    trap->size   = size;

    /* Add new I/O mapping. */
    if (trap->enable && trap->size) {
        io_sethandler(trap->base, trap->size,
                      io_trap_readb, io_trap_readw, io_trap_readl,
                      io_trap_writeb, io_trap_writew, io_trap_writel,
                      trap);
    }
}

void
io_trap_remove(void *handle)
{
    io_trap_t *trap = (io_trap_t *) handle;
    if (!trap)
        return;

    /* Unmap I/O trap before freeing it. */
    io_trap_remap(trap, 0, 0, 0);

    free(trap);
}
