#ifndef DEV_IOPORT_H
#define DEV_IOPORT_H

#include <efi.h>
#include "guest/command.h"

/* ================================================================== */
/* Virtual I/O port dispatch framework                                 */
/*                                                                     */
/* Flat per-port table (65536 entries).  Each port can independently   */
/* register handlers for any subset of {read, write} × {8, 16, 32}    */
/* bit sizes, plus an optional string-I/O handler.  This matches the   */
/* real-hardware decoder model where a given device responds to bus    */
/* cycles of specific sizes only — e.g. PCI CONFIG_ADDRESS at 0xCF8   */
/* decodes dword cycles, while PIIX3 RST_CNT at 0xCF9 decodes byte    */
/* cycles; the two coexist without either one seeing the other's       */
/* traffic.                                                            */
/*                                                                     */
/* There is no automatic byte-decomposition fallback.  If a port has   */
/* not registered a handler for the specific (size, direction) being   */
/* issued, the access is unclaimed: reads return all-1s (bus pull-up), */
/* writes are dropped.  A device that wants, say, outw access to two   */
/* adjacent byte registers must supply a write16 handler explicitly    */
/* and sequence the two byte operations inside it — the dispatcher     */
/* will not do it silently.                                            */
/* ================================================================== */

/* ================================================================== */
/* Hardware register specifications (chip-level headers)               */
/* ================================================================== */

#include "guest/ata_spec.h"
#include "guest/fdc_spec.h"
#include "guest/pic_spec.h"
#include "guest/pit_spec.h"
#include "guest/vga_spec.h"
#include "guest/cmos_spec.h"
#include "guest/i8042_spec.h"
#include "guest/dma_spec.h"
#include "guest/pci_spec.h"

/* ================================================================== */
/* Misc system ports (no dedicated chip module yet)                    */
/* ================================================================== */
#define PORT_A20                    0x0092
#define PORT_SMI_CMD                0x00B2
#define PORT_SMI_STATUS             0x00B3
#define PORT_MATH_CLEAR             0x00F0
#define PORT_LPT2                   0x0278
#define PORT_LPT1                   0x0378
#define PORT_SERIAL4                0x02E8
#define PORT_SERIAL2                0x02F8
#define PORT_SERIAL3                0x03E8
#define PORT_SERIAL1                0x03F8

/* ================================================================== */
/* I/O info (matches vm_io_info_t from vm.h, duplicated to avoid      */
/* circular include — kept in sync manually)                           */
/* ================================================================== */

typedef struct ioport_io {
    UINT16  port;
    BOOLEAN is_in;
    UINT8   size;       /* 1, 2, or 4 bytes */
    BOOLEAN is_rep;
    BOOLEAN is_str;     /* INS/OUTS string I/O */
    UINT8   addr_size;  /* Address-reg width (2/4/8) — only meaningful
                         * when is_str.  See vm.h vm_io_info_t. */
    UINT8   seg;        /* Effective segment index (VM_SEG_*).  Only
                         * meaningful when is_str — see vm.h. */
} ioport_io_t;

/* ================================================================== */
/* Device callbacks                                                    */
/* ================================================================== */

typedef UINT8  (*ioport_read8_fn )(UINT16 port);
typedef void   (*ioport_write8_fn)(UINT16 port, UINT8  val);
typedef UINT16 (*ioport_read16_fn)(UINT16 port);
typedef void   (*ioport_write16_fn)(UINT16 port, UINT16 val);
typedef UINT32 (*ioport_read32_fn)(UINT16 port);
typedef void   (*ioport_write32_fn)(UINT16 port, UINT32 val);

/* ================================================================== */
/* Init / Register                                                     */
/* ================================================================== */

void ioport_init(void);

/* Per-(port, size, direction) registration.  See top-of-file comment
 * for the dispatch contract.  Each setter is independent — a port may,
 * for example, register only a write32 handler (dword-only write-only
 * port) and nothing else, and the dispatcher will reject any other
 * access as unclaimed. */
void ioport_set_read8 (UINT16 port, ioport_read8_fn  fn);
void ioport_set_write8(UINT16 port, ioport_write8_fn fn);

/* Current write8 handler, or NULL.  For the one case where a port legitimately
 * has two owners: a device that must observe writes without displacing the
 * device that answers them, so it installs itself and chains to what it found
 * (86Box stacks handlers per port; we hold one, so the chaining is explicit).
 * Used by the Unit Tester on port 0x80, which is also a DMA page register. */
ioport_write8_fn ioport_get_write8(UINT16 port);

/* Symmetric read side.  Same "who owns this port" question, and the one place
 * it is needed is a test that has to ask whether an address DECODES at all —
 * a NULL here is the negative half of a relocation check (the old address must
 * go dead), which no amount of reading through the guest can express. */
ioport_read8_fn  ioport_get_read8 (UINT16 port);
/* The wider ones — §dual-head's port router (vga_route.c) chains the first card's handlers. */
ioport_read16_fn  ioport_get_read16 (UINT16 port);
ioport_write16_fn ioport_get_write16(UINT16 port);
ioport_read32_fn  ioport_get_read32 (UINT16 port);
ioport_write32_fn ioport_get_write32(UINT16 port);
void ioport_set_read16 (UINT16 port, ioport_read16_fn  fn);
void ioport_set_write16(UINT16 port, ioport_write16_fn fn);
void ioport_set_read32 (UINT16 port, ioport_read32_fn  fn);
void ioport_set_write32(UINT16 port, ioport_write32_fn fn);

/* Chipset decode enable/disable for ISA ports.
 * When decode is disabled (by PIIX3 ISA chip select registers),
 * the port's handlers are not called; reads return 0xFF and writes
 * are dropped, without falling through to PCI.  Default: TRUE
 * (all ports decode-enabled at init). */
void ioport_set_decode(UINT16 port, BOOLEAN enabled);
void ioport_set_decode_range(UINT16 base, UINT16 count, BOOLEAN enabled);

/* ================================================================== */
/* Bus-cycle pacing class                                              */
/* ================================================================== */

/* Real port I/O stalls the CPU for the full bus cycle — ~1 µs for an
 * ISA cycle, ~200 ns for a PCI/chipset-decoded one.  The hypervisor
 * path pays an equivalent cost naturally (IOIO VMEXIT round-trip);
 * JIT port I/O reaches the device model directly and must
 * charge the bus time explicitly, or guest delay loops calibrated in
 * I/O-cycle counts run far too fast (e.g. the AdLib-detect idiom:
 * ~70 status reads expected to span the 80 µs T1 period).
 *
 * Every port defaults to ISA pacing.  Devices that live on the PCI
 * bus or inside the chipset (PCI VGA legacy decode, IDE channels,
 * PCI config mechanism, PIIX4 PM/SMBus) mark their ports fast at
 * registration; PCI I/O BAR ranges are fast automatically.
 *
 * Constants: an 8-bit ISA default I/O cycle is 6 BCLK @ 8.33 MHz
 * (720 ns) plus CPU/host-bridge overhead — whole-IN costs measured on
 * 486/Pentium-era chipsets fall in the 1.0–1.6 µs range; we take a
 * mid value.  PCI I/O reads run ~4–8 PCI clocks @ 33 MHz plus bridge
 * latency, ~200–300 ns end to end. */
#define IOPORT_PACE_ISA_NS   1300
#define IOPORT_PACE_FAST_NS  200

void   ioport_set_bus(UINT16 base, UINT32 count, BOOLEAN fast);
/* ★§pacer — 버스 시간(칩셋·버스 표)과 페이서 없는 판의 스핀 값을 가른다.  장부는 `ioport_bus_ns`, 스핀은 `ioport_pace_ns`. */
UINT32 ioport_bus_ns(UINT16 port);
UINT32 ioport_pace_ns(UINT16 port);
/* 스핀 덮어쓰기 — 버스 사실이 아닌 벽시계 우회 (0 = 안 기다린다).  장부에는 안 닿는다. */
void   ioport_set_spin_ns(UINT16 port, UINT16 ns);

/* Mark a port as needing NO bus-cycle pacing (overrides fast/ISA).  For reads
 * whose timing comes from the device clock, not the I/O count — e.g. the VGA
 * input-status-1 (0x3DA/0x3BA) vretrace poll: the retrace bit flips on the
 * emulated display clock, so polling it fast just burns wall time and cannot
 * desync the guest (unlike the I/O-count delay loops pacing exists for). */
void   ioport_set_nopace(UINT16 port);


/* §pace-override — 포트 하나의 페이싱을 ns 로 직접 지정한다(0 = 클래스 기본값). */
void   ioport_set_pace_ns(UINT16 port, UINT16 ns);

/* ================================================================== */
/* Dispatch                                                            */
/* ================================================================== */

/* General dispatch — handles all I/O types.
 * For normal I/O: reads/writes RAX via global vcpu.
 * For string I/O: delegates to the port's str_fn; unclaimed if absent.
 * Called from handle_io_exit() in vm.c. */
void ioport_dispatch(const ioport_io_t *io);

/* §dev-stat (JIT_STATS=dev) — 장치 접근 빈도.  켜면 포트(ioport.c)와 MMIO 영역(mmio.c)의 입구가 센다. */
extern BOOLEAN g_dev_stat;
/* ★장치 입구의 «느린 길» 문 — 비트 하나라도 서면 ioport_dispatch · region_read/write 가 느린 갈래로 간다.  일반 판의 빠른 길은
 *   이 한 바이트만 본다 (계측을 더해도 분기가 늘지 않는다 — §hyb-meter 는 HYBRID·계측 판에만 비용을 낸다). */
#define DEV_TAP_STAT  0x01u     /* §dev-stat */
#define DEV_TAP_HYB   0x02u     /* §hyb-meter */
extern UINT8 g_dev_tap;
static inline void dev_tap_set(UINT8 bit, BOOLEAN on) { g_dev_tap = on ? (UINT8)(g_dev_tap | bit) : (UINT8)(g_dev_tap & ~bit); }
void ioport_stat_report(void);   /* 창 델타 — 포트별 in/out 상위 */

#endif /* DEV_IOPORT_H */
