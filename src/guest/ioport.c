#include "tools/evpoint.h"   /* io.out · io.in (DESIGN-MACRO §9.4) */
#include "guest/ioport.h"
#include "tools/tsc.h"   /* §pace-flog — tsc_rdtsc */
#include "tools/hyb_meter.h"           /* §hyb-meter */
#include "guest/pci/pci_emu.h"  /* pci_io_port_claimed, pci_io_dispatch */
#include "tools/serial.h"
#include <stdlib.h>              /* getenv — IOUNCLAIMED */
#include "tools/debug/debug_printf.h"
#include "guest/debug/jitrr.h"   /* JIT_RECORD/REPLAY — 포트 읽기값 */
#include "vm.h"                  /* vcpu_seg / vcpu_rip — trace CS:IP */
#include "guest/vga/cirrus_gd54xx.h"  /* osa_rd_push — §gr-write-ring */

/* ================================================================== */
/* Per-port table                                                      */
/* ================================================================== */

typedef struct {
    ioport_read8_fn    read8;
    ioport_write8_fn   write8;
    ioport_read16_fn   read16;
    ioport_write16_fn  write16;
    ioport_read32_fn   read32;
    ioport_write32_fn  write32;
    BOOLEAN            decode;  /* chipset decode enable (default TRUE) */
    UINT8              fast;    /* bus-cycle pacing class: 0 = ISA (~1 µs),
                                 * 1 = PCI/chipset (~200 ns).  See ioport.h. */
    UINT16             pace_ns; /* per-port pacing override in ns; 0 = use the
                                 * bus class below.  For ports whose REAL cycle
                                 * time is what firmware calibrates against. */
    UINT8              nopace;  /* 1 = no bus charge at all — the access is paid for
                                 * elsewhere (ATA data: the command delay already
                                 * carries the transfer time). */
    /* ★§pacer — 스핀 덮어쓰기: 페이서가 «없는» 판에서만 쓰는 벽시계 기다리기 값.  버스 사실이 아니라 우회값이다
     *   (VGA 0x3DA: 래스터가 호스트 벽시계로 돌아 게스트 폴 속도를 실기 쪽으로 늦춰야 했다).  장부(`ioport_bus_ns`)는
     *   이것을 안 본다 — 페이서가 CPU 를 모델 속도로 묶으면 우회가 필요 없다. */
    UINT8              has_spin;
    UINT16             spin_ns;
} ioport_entry_t;

static ioport_entry_t ports[65536];

/* §dev-stat (JIT_STATS=dev) — 포트별 [in/out] 접근 수.  입구가 `ioport_dispatch` 하나라(JIT·VM·문자열 원소) 여기서 센다. */
BOOLEAN g_dev_stat;
UINT8   g_dev_tap;              /* DEV_TAP_* (ioport.h) */
static UINT64 g_io_n[65536][2];
static UINT64 g_io_host[65536];        /* §pace-flog — 포트별 누적 호스트 tsc (JIT_STATS=dev) */
/* §pace-flog — 지난 호출 뒤 호스트 시간이 가장 큰 포트 · 그 몫 · 전체 몫 (tsc) */
void ioport_host_top(UINT32 *port, UINT64 *top, UINT64 *all)
{
    static UINT64 prev[65536];
    UINT64 t = 0, best = 0; UINT32 bp = 0;
    for (UINT32 p = 0; p < 65536; p++) {
        UINT64 d = g_io_host[p] - prev[p]; prev[p] = g_io_host[p];
        t += d; if (d > best) { best = d; bp = p; }
    }
    *port = bp; *top = best; *all = t;
}

/* ================================================================== */
/* Init / Register                                                     */
/* ================================================================== */

void ioport_init(void)
{
    for (UINTN i = 0; i < 65536; i++) {
        ports[i].read8   = NULL;
        ports[i].write8  = NULL;
        ports[i].read16  = NULL;
        ports[i].write16 = NULL;
        ports[i].read32  = NULL;
        ports[i].write32 = NULL;
        ports[i].decode  = TRUE;
        ports[i].fast    = 0;
        ports[i].nopace  = 0;
        ports[i].pace_ns = 0;
        ports[i].has_spin = 0;
        ports[i].spin_ns  = 0;
    }
}

void ioport_set_bus(UINT16 base, UINT32 count, BOOLEAN fast)
{
    for (UINT32 p = base; p < (UINT32)base + count && p < 65536; p++)
        ports[p].fast = fast ? 1 : 0;
}

void ioport_set_decode(UINT16 port, BOOLEAN enabled)
{
    ports[port].decode = enabled;
}

void ioport_set_nopace(UINT16 port)
{
    ports[port].nopace = 1;
}

/* §pace-override — 이 포트의 «실기 사이클 시간» 을 직접 준다.  버스 클래스
 * (ISA 1300 / PCI 200) 로는 표현이 안 되는 포트가 있다: 펌웨어가 그 포트를 읽는
 * **횟수로 시간을 재는** 경우, 필요한 것은 버스 등급이 아니라 1회 비용의 실제
 * 크기다.  0 이면 클래스 기본값을 쓴다. */
void ioport_set_pace_ns(UINT16 port, UINT16 ns)
{
    ports[port].pace_ns = ns;
    ports[port].nopace  = 0;
}

void ioport_set_decode_range(UINT16 base, UINT16 count, BOOLEAN enabled)
{
    for (UINT32 p = base; p < (UINT32)base + count; p++)
        ports[p].decode = enabled;
}

/* §port-diff — 「로드가 포트 소유권 지도를 바꿨나」를 64K 전체로 본다.
 *
 * 장치가 멀쩡히 살아 있어도 디스패치 항목이 비면 게스트의 IN 은 미점유 0xFF 를
 * 받는다.  그건 장치 상태 어디에도 안 남고, 장치 안에 넣은 계측은 «안 불려서»
 * 침묵한다.  그래서 지도 자체를 전/후로 대조한다 — «지운 순간» 만 찍으면 지웠다
 * 다시 등록하는 정상 remap 과 구멍을 남기는 결함이 구별되지 않는다.
 *
 * 전/후 사이에는 누가 지웠는지도 적어 둔다(포트별 마지막 호출자).  「잃었다」
 * 줄이 곧바로 지운 자리를 가리키게 — 같은 부류(«없음» 표기를 주소 0 으로 실어
 * 남의 포트를 지우는 것)를 한 판에 원인까지 드러낸다.  기록은 창이 열린 동안만. */
static ioport_read8_fn  snap_r8[65536];
static ioport_write8_fn snap_w8[65536];
static void            *snap_clr[65536];
static int              snap_taken, snap_rec;

void ioport_owner_snapshot(void)
{
    for (int i = 0; i < 65536; i++) {
        snap_r8[i] = ports[i].read8; snap_w8[i] = ports[i].write8; snap_clr[i] = NULL;
    }
    snap_taken = 1; snap_rec = 1;
}

void ioport_owner_diff(const char *tag)
{
    snap_rec = 0;
    if (!snap_taken) { serial_printf("[port-diff] %a — 기준 없음\n", tag); return; }
    int lost = 0, gained = 0, moved = 0;
    for (int i = 0; i < 65536; i++) {
        ioport_read8_fn a = snap_r8[i], b = ports[i].read8;
        ioport_write8_fn aw = snap_w8[i], bw = ports[i].write8;
        if (a == b && aw == bw) continue;
        const char *kind = (a && !b) ? "★주인을 잃었다" : (!a && b) ? "새로 잡혔다" : "주인이 바뀌었다";
        if (a && !b) lost++; else if (!a && b) gained++; else moved++;
        if (lost + gained + moved <= 48)
            serial_printf("[port-diff] %a %x: %a  r8 %lx→%lx  w8 %lx→%lx  ← 지운 곳 %lx\n",
                          tag, (UINT64)i, kind,
                          (UINT64)(UINTN)a, (UINT64)(UINTN)b,
                          (UINT64)(UINTN)aw, (UINT64)(UINTN)bw,
                          (UINT64)(UINTN)snap_clr[i]);
    }
    serial_printf("[port-diff] %a — 잃음 %d · 얻음 %d · 교체 %d\n",
                  tag, (INT64)lost, (INT64)gained, (INT64)moved);
}

void ioport_set_read8 (UINT16 port, ioport_read8_fn  fn)
{
    if (snap_rec && !fn && ports[port].read8)
        snap_clr[port] = __builtin_return_address(0);
    ports[port].read8   = fn;
}
void ioport_set_write8(UINT16 port, ioport_write8_fn fn)
{
    if (snap_rec && !fn && ports[port].write8)
        snap_clr[port] = __builtin_return_address(0);
    ports[port].write8  = fn;
}
ioport_write8_fn ioport_get_write8(UINT16 port) { return ports[port].write8; }
ioport_read8_fn  ioport_get_read8 (UINT16 port) { return ports[port].read8;  }
ioport_read16_fn  ioport_get_read16 (UINT16 port) { return ports[port].read16;  }
ioport_write16_fn ioport_get_write16(UINT16 port) { return ports[port].write16; }
ioport_read32_fn  ioport_get_read32 (UINT16 port) { return ports[port].read32;  }
ioport_write32_fn ioport_get_write32(UINT16 port) { return ports[port].write32; }
void ioport_set_read16 (UINT16 port, ioport_read16_fn  fn) { ports[port].read16  = fn; }
void ioport_set_write16(UINT16 port, ioport_write16_fn fn) { ports[port].write16 = fn; }
void ioport_set_read32 (UINT16 port, ioport_read32_fn  fn) { ports[port].read32  = fn; }
void ioport_set_write32(UINT16 port, ioport_write32_fn fn) { ports[port].write32 = fn; }

/* ================================================================== */
/* Central dispatch                                                    */
/* ================================================================== */

/* Is this port claimed by an ISA-side handler at any size/direction?
 * Used to decide whether to fall through to PCI I/O BAR dispatch. */
static BOOLEAN isa_owned(const ioport_entry_t *e)
{
    return e->read8  || e->write8
        || e->read16 || e->write16
        || e->read32 || e->write32;
}

/* §wide-decompose — is this port WIDE-NATIVE, i.e. does anything claim a
 * 16- or 32-bit cycle on it, in either direction?
 *
 * This predicate is the whole safety story of the byte-decomposition fallback
 * below, so it is deliberately asymmetric: it answers for BOTH directions even
 * though a given dispatch only cares about one.  A port that anybody treats as
 * wide-native is one we refuse to split, full stop. */
static BOOLEAN wide_native(const ioport_entry_t *e)
{
    return e->read16 || e->write16 || e->read32 || e->write32;
}

/* A wide cycle serviced as N byte cycles, exactly the way the bus does it.
 * Bytes nobody claims read as all-1s (bus pull-up), matching the single-byte
 * unclaimed answer — mirrors 86Box io.c inw/inl, which seeds 0xFF..F and ANDs
 * each byte handler's result in. */
static UINT32 decompose_read(UINT16 port, UINT8 n)
{
    UINT32 v = 0;
    for (UINT8 i = 0; i < n; i++) {
        UINT16 p = (UINT16)(port + i);
        UINT8  b = ports[p].read8 ? ports[p].read8(p) : 0xFFu;
        v |= (UINT32)b << (8 * i);
    }
    return v;
}

/* Write side of the same split.  Returns TRUE if ANY byte was claimed — the
 * caller reports that as "handled" so an entirely-unclaimed wide write still
 * reaches the IOUNCLAIMED report instead of being counted as delivered. */
static BOOLEAN decompose_write(UINT16 port, UINT8 n, UINT32 val)
{
    BOOLEAN any = FALSE;
    for (UINT8 i = 0; i < n; i++) {
        UINT16 p = (UINT16)(port + i);
        if (ports[p].write8) {
            ports[p].write8(p, (UINT8)(val >> (8 * i)));
            any = TRUE;
        }
    }
    return any;
}

/* ★§pacer — 접근 한 번의 «버스 시간» (칩셋·버스 모델의 표: 포트 덮어쓰기(칩셋 사실 — PIT 1 µs) · 종류(ISA / PCI·칩셋) ·
 *   nopace 는 0).  CPU 모델과 무관하다 — 장부가 현재 클럭으로 사이클로 바꾼다 (docs/cpu/DESIGN-PACER.md §5.3·§5.5). */
UINT32 ioport_bus_ns(UINT16 port)
{
    ioport_entry_t *e = &ports[port];
    if (e->pace_ns)
        return e->pace_ns;        /* §pace-override — 칩셋 사실 */
    if (e->nopace)
        return 0;
    if (e->fast)
        return IOPORT_PACE_FAST_NS;
    /* PCI I/O BAR ranges (dynamic, not ISA-owned) are PCI-paced. */
    if (!isa_owned(e) && pci_io_port_claimed(port))
        return IOPORT_PACE_FAST_NS;
    return IOPORT_PACE_ISA_NS;
}

/* 페이서가 없는 판의 벽시계 기다리기 — 버스 시간, 단 스핀 덮어쓰기가 있으면 그것. */
UINT32 ioport_pace_ns(UINT16 port)
{
    ioport_entry_t *e = &ports[port];
    if (e->has_spin)
        return e->spin_ns;
    return ioport_bus_ns(port);
}

void ioport_set_spin_ns(UINT16 port, UINT16 ns)
{
    ports[port].has_spin = 1;
    ports[port].spin_ns  = ns;
}

/* Write all-1s of the access width into RAX (bus pull-up on unclaimed
 * read). */
static void unclaimed_read_to_rax(UINT8 size)
{
    UINT64 rax = GET_RAX();
    UINT64 mask = (size == 1) ? 0xFFULL
                : (size == 2) ? 0xFFFFULL
                :               0xFFFFFFFFULL;
    SET_RAX((rax & ~mask) | mask);
}

/*
 * Full port-I/O trace — the direct counterpart of 86Box's ENABLE_IO_LOG, down
 * to the `[CS:IP] in b(port) = val` / `outb(port, val)` shape.  That is on
 * purpose: when the SAME period BIOS ROM runs on both axes (BIOS_ROM=), the two
 * logs can be diffed as CODE PATHS and a divergence lands on an exact
 * instruction.  A PCI-only trace cannot do that — the branch that picks the
 * path is usually decided by some other device's answer (KBC status, CMOS, a
 * chipset scratch port), which is invisible until everything is logged.
 *
 * Very hot (VGA/PIT hammer this), so it stays behind the class gate: with
 * DBG_CLS_IO off the cost is the single byte load debug_printf compiles to.
 * Console: `log io`.
 */
extern vcpu_t *vcpu;
static void io_trace(const ioport_io_t *io, UINT32 val, BOOLEAN claimed)
{
    /* Mask to the access width — callers hand us RAX for writes, and printing
     * the full register instead of the byte actually driven onto the bus makes
     * the log useless for diffing against 86Box. */
    /* ★0x3DA 읽기는 접는다.  이건 수직귀선 폴이라 초당 수백만 건이 나온다 —
     * 한 줄씩 찍으면 계측이 게스트를 기어가게 만들어 «관측이 증상을 만든다»
     * ([[feedback_never_leave_hotpath_instrumentation]]).  폴 횟수가 필요하면
     * VGA 트레이스(VGATRACE=1)가 프레임별로 이미 세고 있고, 86Box 쪽 짝은
     * geomdump 의 osa_3da_reads 다.
     * ★★86Box 와 lockstep 이 **아니다**.  저쪽 io.c 의 `if (port != 0x03DA)` 는
     * osa_vgap() 만 감싸고 io_log() 는 무조건 부른다 — 실측 2026-08-18, 한 콜드
     * 부팅 로그에 in b(03DA) 가 4,825,435 줄, 우리는 0 줄.  그래서 양축 «사건열»
     * 대조는 게스트가 귀선을 폴링하는 구간마다 그만큼 어긋난다: 비교 도구는
     * 오라클 쪽 0x3DA 를 빼고 맞대야 한다. */
    if (io->is_in && io->port == 0x3DA)
        return;

    val &= (io->size == 1) ? 0xFFu : (io->size == 2) ? 0xFFFFu : 0xFFFFFFFFu;

    /* §gr-write-ring — GC index/data WRITES into the same ring the GC reads go
     * into (§read-ring, cirrus_gd54xx.c), dumped at the GR0B<-2e landmark.
     * ★Hooked HERE, at the port layer, not inside the VGA card: the open
     * question is whether a bank-register write the oracle makes is one the
     * guest never issued or one WE dropped, and a probe inside the card cannot
     * tell those apart — it is downstream of the drop.  io_trace runs on the
     * claimed AND unclaimed paths, which is exactly the fork. */
    /* §gr-write-ring, widened.  The GC/SR ports alone did not contain the read
     * that decides whether the driver banks at all, and the obvious remaining
     * candidates are the CRTC extension registers and the Cirrus HIDDEN DAC
     * register (the 4x-read-0x3C6 unlock), which no probe was watching.  Tagged
     * 'R'/'W' so they interleave with, but stay distinguishable from, the
     * card-side pushes. */
    if (io->port == 0x3C6 || io->port == 0x3C2 || io->port == 0x3C3 ||
        io->port == 0x3CC || io->port == 0x3D4 || io->port == 0x3D5)
        osa_rd_push(io->is_in ? 'R' : 'W', (UINT32)io->port << 8, val & 0xFFu);

    if (!io->is_in && (io->port == 0x3CE || io->port == 0x3CF)) {
        if (io->size >= 2 && io->port == 0x3CE) {      /* word OUT = index+data */
            osa_rd_push('o', 0x3CE00u, val & 0xFFu);
            osa_rd_push('o', 0x3CF00u, (val >> 8) & 0xFFu);
        } else {
            osa_rd_push('o', (UINT32)io->port << 8, val & 0xFFu);
        }
    }

    /* cs:ip 는 인자 «안» 에서 읽는다 — 매크로가 클래스가 꺼져 있으면 인자를 평가하지 않는다 (vCPU 상태 읽기는 간접 호출). */
#define IO_CS (vcpu ? (UINT64)vcpu_seg(vcpu, VM_SEG_CS).selector : 0)
#define IO_IP (vcpu ? (UINT64)(vcpu_rip(vcpu) & 0xFFFFu) : 0)
    const char *w = (io->size == 1) ? "b" : (io->size == 2) ? "w" : "l";
    (void)w;
    if (io->is_in)
        debug_printf(DBG_CLS_IO, "[%x:%x] in %a(%x) = %x%a\n",
                     IO_CS, IO_IP, w, (UINT64)io->port, (UINT64)val,
                     claimed ? "" : "  (unclaimed)");
    else
        debug_printf(DBG_CLS_IO, "[%x:%x] out%a(%x, %x)%a\n",
                     IO_CS, IO_IP, w, (UINT64)io->port, (UINT64)val,
                     claimed ? "" : "  (unclaimed)");
#undef IO_CS
#undef IO_IP
}

static void ioport_dispatch_live(const ioport_io_t *io);
extern volatile UINT64 g_vram_ugen;   /* §vbe-dirty (mmio.h) */

/* 게스트가 보는 포트 읽기값의 입구는 여기 하나다 (JIT·VM·문자열 원소 전부) — 기록/재생은
 * 라이브 디스패치를 그대로 돌린 뒤(장치 부수효과 유지) 값만 적거나 덮는다 (jitrr.h). */
void ioport_dispatch(const ioport_io_t *io)
{
    if (!io->is_in && ((UINT16)(io->port - 0x3B0u) < 0x30u || (UINT16)(io->port - 0x1CEu) < 3u)) g_vram_ugen++;   /* §vbe-dirty — VGA · DISPI 포트 쓰기 */
    if (__builtin_expect(g_dev_tap, 0)) {
        if (g_dev_stat) {
            UINT64 t0 = tsc_rdtsc();
            g_io_n[io->port][io->is_in ? 0 : 1]++;
            ioport_dispatch_live(io);
            g_io_host[io->port] += tsc_rdtsc() - t0;      /* §pace-flog — 포트별 호스트 시간 */
        } else if ((g_dev_tap & DEV_TAP_HYB) && t_hyb_vcpu) {   /* §fx-share — 장치 함수 시간 (계측 판만) */
            UINT64 t0 = tsc_rdtsc(); ioport_dispatch_live(io); hyb_meter_add_cb(tsc_rdtsc() - t0);
        } else
            ioport_dispatch_live(io);
        if ((g_dev_tap & DEV_TAP_HYB) && t_hyb_vcpu) {      /* §hyb-meter — 두 엔진 공통 입구 · is_rep = 문자열 원소 */
            UINT64 m_ = (io->size == 1) ? 0xFFULL : (io->size == 2) ? 0xFFFFULL : 0xFFFFFFFFULL;
            hyb_meter_dev_slow(HYB_DEV_IO, io->port, (UINT8)io->size, io->is_in,
                               io->is_in ? (UINT32)(GET_RAX() & m_) : 0, io->is_str || io->is_rep);
        }
    } else
        ioport_dispatch_live(io);
    /* §mac-io — a port a macro watches: what the guest wrote, or the value it read */
    if (__builtin_expect(g_evp_on[EVP_IO_OUT] | g_evp_on[EVP_IO_IN], 0) && evp_io_watched(io->port)) {
        const evp_t p = io->is_in ? EVP_IO_IN : EVP_IO_OUT;
        if (evp_on(p)) {
            const UINT64 m_ = (io->size == 1) ? 0xFFULL : (io->size == 2) ? 0xFFFFULL : 0xFFFFFFFFULL;
            evp_fire(p, io->port, (INT64)(GET_RAX() & m_), io->size, NULL);
        }
    }
    if (__builtin_expect(g_jrr_mode == JRR_OFF, 1) || !io->is_in || !t_jrr_vcpu) return;
    UINT64 mask = (io->size == 1) ? 0xFFULL : (io->size == 2) ? 0xFFFFULL : 0xFFFFFFFFULL;
    UINT64 rax = GET_RAX();
    UINT32 val = (UINT32)(rax & mask);
    jrr_in(io->port, io->size, &val);
    if (g_jrr_mode == JRR_REPLAY) SET_RAX((rax & ~mask) | ((UINT64)val & mask));
}

static void ioport_dispatch_live(const ioport_io_t *io)
{
    /*
     * Two-level dispatch mirroring real hardware:
     *   1st: ISA fixed handlers (hardwired port addresses)
     *   2nd: PCI I/O BAR dispatch (dynamic, PIIX3 decode logic)
     *
     * A port is ISA-owned if any handler (any size, any direction) is
     * registered on it.  Within an ISA-owned port the specifically
     * registered (size, direction) handler is called when it exists.
     *
     * §wide-decompose — when it does NOT exist, a 16/32-bit cycle falls
     * back to N byte cycles, but ONLY on a port that nothing treats as
     * wide-native (wide_native() above).  That is what the bus does: an
     * 8-bit device never asserts IOCS16#, so the bus controller splits
     * the access and the device only ever sees byte cycles.  86Box does
     * the same (io.c inw/inl: `if (p->inb && !p->inw)`).
     *
     * ★The wide_native() guard is not decoration — it is the memory of
     * commit 6c4d22bd (2026-04-20), which removed decomposition wholesale
     * because it had been applied INDISCRIMINATELY: outl(0xCF8) was spread
     * over bytes CF8/CF9/CFA/CFB and the PIIX3 reset stub sitting at byte
     * 0xCF9 swallowed the BDF field of every PCI CONFIG_ADDRESS write, so
     * SeaBIOS saw every slot as 0:00.0 = 8086:1237.  That same commit also
     * gave every wide-native port an explicit wide handler (pci_cf8
     * read/write32, pci_cfc 16/32, piix4_acpi PM, piix3_ide BMDMA, vga_regs
     * 3B4/3C4/3CE/3D4), and this guard is what turns those registrations
     * into the fix: 0xCF8 and 0xCFC carry read32/write32, so no cycle of
     * any width decomposes there and the BDF can never reach 0xCF9 again.
     *
     * Deliberately narrow in two more ways: the BASE port must itself be
     * byte-claimed (we split into a device we can see, not into whatever
     * happens to sit at port+1), and pacing is unchanged — ioport_pace_ns()
     * still charges one cycle, not N.  Both are conservative against the
     * only failure this fallback can have, which is crossing an ownership
     * boundary.
     *
     * Measured 2026-08-20 (win95-virge-sysanalysis, both axes resumed from
     * one snapshot): Win95 detection reads a WORD at 0x2FE (COM2 MSR +
     * scratch) and 0x37E.  Every byte in those ranges already matched the
     * oracle; only the word cycle did not — ours 0xFFFF against 0x0000,
     * because our UART/LPT register read8 only (com.c, lpt.c).
     */
    ioport_entry_t *e = &ports[io->port];
    BOOLEAN owned = isa_owned(e);

    /* ISA port exists but chipset has disabled its decode — unclaimed.
     * Do NOT fall through to PCI in this case; real hardware would not
     * re-route the cycle to PCI just because the ISA decoder is off. */
    if (owned && !e->decode) {
        if (io->is_in)
            unclaimed_read_to_rax(io->size);
        io_trace(io, io->is_in ? 0xFFFFFFFFu : (UINT32)GET_RAX(), FALSE);
        return;
    }

    /* No ISA handler on this port — give PCI a shot. */
    if (!owned && pci_io_port_claimed(io->port)) {
        pci_io_dispatch(io);
        io_trace(io, (UINT32)GET_RAX(), TRUE);
        return;
    }

    /* --- ISA path (owned, or unowned with no PCI claim) --- */

    if (io->is_in) {
        UINT32 val;
        switch (io->size) {
        case 1: val = e->read8  ? e->read8 (io->port) : 0xFFu;       break;
        case 2: val = e->read16 ? e->read16(io->port)
                    : (e->read8 && !wide_native(e)) ? decompose_read(io->port, 2)
                    : 0xFFFFu;                                       break;
        case 4: val = e->read32 ? e->read32(io->port)
                    : (e->read8 && !wide_native(e)) ? decompose_read(io->port, 4)
                    : 0xFFFFFFFFu;                                   break;
        default: val = 0xFFFFFFFFu; break;
        }
        UINT64 rax = GET_RAX();
        UINT64 mask = (io->size == 1) ? 0xFFULL
                    : (io->size == 2) ? 0xFFFFULL
                    :                   0xFFFFFFFFULL;
        SET_RAX((rax & ~mask) | ((UINT64)val & mask));
        io_trace(io, val, owned);
    } else {
        UINT64 rax = GET_RAX();
        BOOLEAN handled = FALSE;
        switch (io->size) {
        case 1: if (e->write8 ) { e->write8 (io->port, (UINT8 )rax); handled = TRUE; } break;
        case 2: if (e->write16) { e->write16(io->port, (UINT16)rax); handled = TRUE; }
                else if (e->write8 && !wide_native(e))
                    handled = decompose_write(io->port, 2, (UINT32)rax);
                break;
        case 4: if (e->write32) { e->write32(io->port, (UINT32)rax); handled = TRUE; }
                else if (e->write8 && !wide_native(e))
                    handled = decompose_write(io->port, 4, (UINT32)rax);
                break;
        default: break;
        }
        io_trace(io, (UINT32)rax, handled);
        /* IOUNCLAIMED — a write NOBODY answered.  On real hardware that is a
         * cycle that decoded nowhere; in an emulator it is just as often a device
         * we have not written yet, and the guest cannot tell us which.  The
         * symptom it produces is silence: the guest proceeds as if the write took
         * effect and the effect never happens.  One line per distinct port, so a
         * mode set that drives an absent engine says so instead of showing up
         * later as a screen that "did not get cleared". */
        if (!handled) {
            static int en = -1;
            if (en < 0) { const char *v = getenv("IOUNCLAIMED"); en = (v && *v && *v != '0'); }
            if (en) {
                static UINT8 seen[65536 / 8];
                static UINT32 shown;
                if (!(seen[io->port >> 3] & (1u << (io->port & 7))) && shown < 128u) {
                    seen[io->port >> 3] |= (UINT8)(1u << (io->port & 7));
                    shown++;
                    serial_printf("[IOUNCLAIMED] w%u %04x <- %08x\n",
                                  (UINT64)io->size, (UINT64)io->port, (UINT64)rax);
                }
            }
        }
    }
}

/* §dev-stat — 창 델타: 합계 한 줄 + 많은 순 포트 (0 인 포트는 안 찍는다, 상위 16). */
void ioport_stat_report(void)
{
    static UINT64 prev[65536][2], d[65536];
    UINT64 ti = 0, to = 0;
    for (UINT32 p = 0; p < 65536u; p++) {
        UINT64 i = g_io_n[p][0] - prev[p][0], o = g_io_n[p][1] - prev[p][1];
        ti += i; to += o; d[p] = i + o;
    }
    serial_printf("[dev] io in %lu out %lu\n", ti, to);
    for (int k = 0; k < 16; k++) {
        UINT32 m = 0;
        for (UINT32 p = 1; p < 65536u; p++) if (d[p] > d[m]) m = p;
        if (!d[m]) break;
        serial_printf("[dev] io %x in %lu out %lu\n", (UINT64)m, g_io_n[m][0] - prev[m][0], g_io_n[m][1] - prev[m][1]);
        d[m] = 0;
    }
    for (UINT32 p = 0; p < 65536u; p++) { prev[p][0] = g_io_n[p][0]; prev[p][1] = g_io_n[p][1]; }
}
