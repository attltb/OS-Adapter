/*
 * banshee.c — 3dfx Banshee / Voodoo3 card layer (docs/device/DESIGN-P4-CLASS.md §4 · V1).
 *
 * What is here (V1): PCI identity · memBaseAddr0 (register space: the I/O-remap part) ·
 * memBaseAddr1 (linear frame buffer, incl. the tiled region above lfbMemoryConfig's tile
 * base) · ioBaseAddr (the 256-byte register file, with 3B0-3DF forwarded to the VGA core) ·
 * the init / PLL / DAC / video-processor registers stored · DDC · the VGA vertical-retrace
 * interrupt gate.  The registers are stored and read back; the ones that change the
 * picture (vidProcCfg desktop, CLUT, cursor, PLL clock, vgaInit1 banks) are consumed in V2.
 * Not here: 2D engine + CMDFIFO (V3), 3D (V4), snapshot (V6).
 *
 * Model: 86Box vid_voodoo_banshee.c (oracle), checked against the Voodoo3 spec r1.0
 * (docs/ref/datasheets/3dfx-Voodoo3-Spec-r1.0-1999-11.txt — «spec» below).  Where the two
 * differ the choice is written at the line.  Card state lives here (not in `vs`): vs is a
 * serialized struct head, and this card's snapshot module is V6.
 */
#include <stdlib.h>   /* getenv (BANSHEE_TRACE) · calloc — implicit int getenv truncated the pointer */
#include "guest/vga/banshee.h"
#include "guest/vga/vga_device.h"
#include "guest/vga/vga_state.h"
#include "guest/vga/ddc.h"
#include "guest/pci/i845.h"   /* V7 — the AGP bridge */
#include "guest/pci/pci_emu.h"
#include "guest/ioport.h"
#include "guest/mmio.h"
#include "guest/command.h"   /* mem_read* — BANSHEE_WHO */
#include "tools/serial.h"
#include "vm.h"
#include "kvm.h"
#include "fs/meta.h"
#include "tools/timer.h"   /* §whpx-ramfifo tick */

BOOLEAN vga_vretrace_now(void);     /* vga_regs.c */
void    s3v_vsync_observe(void);    /* vbe.c §vsync-lazy */
void    vga_retime(const char *why);                 /* vga_regs.c — calculate_retrace_timing */
void    banshee_bank_update(void);  /* vbe.c — the 0xA0000 window follows vgaInit1 */

/* The 86Box engine side (src/guest/vga/voodoo/vid_voodoo_banshee_core.c) — V3. */
extern int      voodoo_banshee_start(UINT8 *vram, UINT32 vram_bytes, UINT8 *changedvram);   /* voodoo.c */
extern UINT32   bcore_status(void);
extern UINT32   bcore_reg_readl(UINT32 addr);
extern void     bcore_reg_writew(UINT32 addr, UINT16 v);
extern void     bcore_reg_writel(UINT32 addr, UINT32 v);
extern void     bcore_lfb_written(UINT32 vram_addr);
extern void     bcore_lfb_memory_config(UINT32 v);
extern void     bcore_misc_init0(UINT32 v);
extern void     bcore_screen_size(UINT32 v);
extern int      bcore_cmdfifo_range(int n, UINT32 *base, UINT32 *end);
extern void     bcore_ramfifo_mode(int on);   /* §whpx-ramfifo (vid_voodoo_banshee_core.c) */
extern void     bcore_ramfifo_sync(void);
/* §whpx-ramfifo (DESIGN-WINDOWS-PORT) — -1 undecided · 0 the carve (OSA_RAMFIFO=0) · 1 the CMDFIFO stays RAM and every
 * register / port access (and a lazy 1 ms BSP tick) first hands the engine what the guest stored there. */
static int g_rf = -1;
static void rf_tick(void *a, UINT64 sched) { (void)a; (void)sched; bcore_ramfifo_sync(); }
static void rf_decide(void)
{
    if (g_rf >= 0) return;
    g_rf = kvm_backend_ram_cmdfifo() ? 1 : 0;
    bcore_ramfifo_mode(g_rf);
    if (!g_rf) return;
    int h = timer_register_bsp(rf_tick, NULL, 1000);
    if (h >= 0) timer_set_lazy(h, TRUE);           /* when the vCPU comes out anyway — no exits of its own */
    serial_printf("[banshee] §ramfifo on — the CMDFIFO stays RAM · sync at register access · BSP tick %d\n", (INT64)h);
}
#define RF_SYNC() do { if (g_rf > 0) bcore_ramfifo_sync(); } while (0)

/* BNS_POLL_STATS=1 (진단 · 12-07) — 상태 레지스터 «폴링 한 번» 의 길이.  한 번 = busy 비트 (9) 가 선 첫 읽기 → busy 가 내려간 첫 읽기.
 *   엔진별 (그 한 번을 시작한 엔진) 로 길이 분포 · 읽기 수 · 합을 10 s 마다 `[bns-poll]` 한 줄.  Hybrid 판정이 폴링을 어떻게 볼지의 근거. */
#include "tools/tsc.h"
#include "guest/cpu/x86/cpu_mode.h"
static int     g_pst = -1;
static BOOLEAN g_pin;  static int g_peng;  static UINT64 g_pt0, g_preads;
#define PST_B 7
static const UINT32 g_pst_edge[PST_B - 1] = { 10, 100, 1000, 3000, 10000, 100000 };   /* µs — < 10 · < 100 · < 1 ms · < 3 ms · < 10 ms · < 100 ms · ≥ */
static UINT64  g_ph[2][PST_B], g_pn[2], g_pus[2], g_prd[2], g_pmax[2], g_prep_t;
static void poll_note(UINT32 v)
{
    if (g_pst < 0) { const char *e = getenv("BNS_POLL_STATS"); g_pst = e && *e && *e != '0'; }
    if (!g_pst) return;
    UINT64 now = tsc_rdtsc();
    if (v & 0x200u) {
        if (!g_pin) { g_pin = TRUE; g_pt0 = now; g_preads = 0; g_peng = (int)vcpu_cpu(); }
        g_preads++;
    } else if (g_pin) {
        g_pin = FALSE;
        UINT64 us_ = tsc_to_us(now - g_pt0); int k = g_peng == VCPU_CPU_JIT_ONLY, b = 0;
        while (b < PST_B - 1 && us_ >= g_pst_edge[b]) b++;
        g_ph[k][b]++; g_pn[k]++; g_pus[k] += us_; g_prd[k] += g_preads + 1u; if (us_ > g_pmax[k]) g_pmax[k] = us_;
    }
    if (!g_prep_t) g_prep_t = now;
    if (tsc_to_us(now - g_prep_t) >= 10000000u) {
        g_prep_t = now;
        for (int k = 0; k < 2; k++) if (g_pn[k])
            serial_printf("[bns-poll] %a 폴링 %lu 번 · 합 %lu ms · 평균 %lu µs (읽기 %lu 번) · 최대 %lu µs | <10µs %lu · <100µs %lu · <1ms %lu · <3ms %lu · <10ms %lu · <100ms %lu · ≥100ms %lu\n",
                          k ? "JIT" : "HV", g_pn[k], g_pus[k] / 1000u, g_pus[k] / g_pn[k], g_prd[k] / g_pn[k], g_pmax[k],
                          g_ph[k][0], g_ph[k][1], g_ph[k][2], g_ph[k][3], g_ph[k][4], g_ph[k][5], g_ph[k][6]);
        memset(g_ph, 0, sizeof g_ph); memset(g_pn, 0, sizeof g_pn); memset(g_pus, 0, sizeof g_pus); memset(g_prd, 0, sizeof g_prd); memset(g_pmax, 0, sizeof g_pmax);
    }
}
extern UINT32   bcore_overlay_addr(void);
extern void     bcore_vsync(void);
static BOOLEAN  g_engine;           /* the engine is up (banshee_engine_start) */
/* BANSHEE_TRACE=1 — every register-space / I/O-BAR access except status reads (driver bring-up) · 2 = those too · 3 = only the DAC's (gamma) and vidProcCfg. */
static int      g_trace = -1;
static void trc(const char *what, UINT32 a, UINT32 v, UINT32 size)
{
    if (g_trace < 0) { const char *e = getenv("BANSHEE_TRACE"); g_trace = e && *e ? (int)(*e - '0') : 0; }
    if (!g_trace || (g_trace == 3 && ((a & 0x1ffff00) || (a & 0xfc) < 0x4c || (a & 0xfc) > 0x5c))) return;
    static UINT32 n;
    if (++n > 20000) return;
    serial_printf("[bns-trc] %a %x = %x (%u)\n", what, (UINT64)a, (UINT64)v, (UINT64)size);
}
void    vga_vint_update(void);      /* vbe.c */

/* ---- register file offsets (86Box enum · spec §10 «Init/Video registers») ---- */
enum {
    Init_status = 0x00, Init_pciInit0 = 0x04, Init_sipMonitor = 0x08, Init_lfbMemoryConfig = 0x0c,
    Init_miscInit0 = 0x10, Init_miscInit1 = 0x14, Init_dramInit0 = 0x18, Init_dramInit1 = 0x1c,
    Init_agpInit0 = 0x20, Init_tmuGbeInit = 0x24, Init_vgaInit0 = 0x28, Init_vgaInit1 = 0x2c,
    Init_2dCommand = 0x30, Init_2dSrcBaseAddr = 0x34, Init_strapInfo = 0x38,
    PLL_pllCtrl0 = 0x40, PLL_pllCtrl1 = 0x44, PLL_pllCtrl2 = 0x48,
    DAC_dacMode = 0x4c, DAC_dacAddr = 0x50, DAC_dacData = 0x54,
    Video_maxRgbDelta = 0x58, Video_vidProcCfg = 0x5c,
    Video_hwCurPatAddr = 0x60, Video_hwCurLoc = 0x64, Video_hwCurC0 = 0x68, Video_hwCurC1 = 0x6c,
    Video_vidSerialParallelPort = 0x78,
    Video_vidChromaKeyMin = 0x8c, Video_vidChromaKeyMax = 0x90,
    Video_vidScreenSize = 0x98, Video_vidOverlayStartCoords = 0x9c, Video_vidOverlayEndScreenCoords = 0xa0,
    Video_vidOverlayDudx = 0xa4, Video_vidOverlayDudxOffsetSrcWidth = 0xa8, Video_vidOverlayDvdy = 0xac,
    Video_vidOverlayDvdyOffset = 0xe0, Video_vidDesktopStartAddr = 0xe4, Video_vidDesktopOverlayStride = 0xe8,
};

#define VIDSERIAL_DDC_EN     (1u << 18)
#define VIDSERIAL_DDC_DCK_W  (1u << 19)
#define VIDSERIAL_DDC_DDA_W  (1u << 20)
#define VIDSERIAL_DDC_DCK_R  (1u << 21)
#define VIDSERIAL_DDC_DDA_R  (1u << 22)
#define VIDSERIAL_I2C_EN     (1u << 23)
#define VIDSERIAL_I2C_SCK_W  (1u << 24)
#define VIDSERIAL_I2C_SDA_W  (1u << 25)
#define VIDSERIAL_I2C_SCK_R  (1u << 26)
#define VIDSERIAL_I2C_SDA_R  (1u << 27)

#define BANSHEE_DECODE_MASK  0x1FFFFFFu    /* 32 MB windows (86Box svga.decode_mask · spec «32 Mbytes») */
/* A window is placed only where it fits between guest RAM and the platform MMIO (IOAPIC ·
 * LAPIC at FEC00000+): a BAR sizing probe writes all-ones (→ FE000000) with decode on, and
 * a 32 MB window there would cover the APICs until the firmware writes the real base. */
#define BANSHEE_WINDOW_END   0xFEC00000ULL
static BOOLEAN window_ok(UINT64 base)
{
    return base && base >= g_guest_ram_size && base + BANSHEE_DECODE_MASK + 1u <= BANSHEE_WINDOW_END;
}

typedef struct {
    UINT32 pciInit0, lfbMemoryConfig, miscInit0, miscInit1, dramInit0, dramInit1, agpInit0;
    UINT32 vgaInit0, vgaInit1, command_2d, srcBaseAddr_2d;
    UINT32 pllCtrl0, pllCtrl1, pllCtrl2, dacMode, dacAddr;
    UINT32 maxRgbDelta, vidProcCfg, hwCurPatAddr, hwCurLoc, hwCurC0, hwCurC1;
    UINT32 vidSerialParallelPort, vidChromaKeyMin, vidChromaKeyMax, vidScreenSize;
    UINT32 ovlStart, ovlEnd, ovlDudx, ovlDudxOffsetSrcWidth, ovlDvdy, ovlDvdyOffset;
    UINT32 vidDesktopStartAddr, vidDesktopOverlayStride;
    UINT32 clut[512];          /* dacData — two 256-entry tables, 24-bit (86Box svga.pallook) */
} banshee_regs_t;

static BOOLEAN        g_bns_on;
static banshee_regs_t B;
static pci_device_t  *g_bns_pci;
/* V7 — the board's straps (spec §21): an AGP board pulls VMI_DATA_3 (AGP Enable) and VMI_DATA_2 (66 MHz) high
 * (strapInfo · miscInit1 b28:24 · PCI status 66 MHz).  ★Measured: the 3dfx 1.07 driver's «AGP bus» flag is set
 * with or without these (it reads 7 either way) — kept because it is what an AGP board reports, not because a
 * guest needed it.  86Box answers the PCI word 0x40 for its AGP cards too. */
static BOOLEAN        g_bns_agp;
static UINT32 bns_strap(void) { return 0x00000040u | (g_bns_agp ? 0x0Cu : 0u); }
static int            g_reg_lo = -1, g_reg_hi = -1;     /* memBaseAddr0 regions */
static UINT64         g_reg_base;
static int            g_lfb_trap = -1;                  /* memBaseAddr1 above the direct part */
static UINT64         g_lfb_trap_base;
static UINT32         g_lfb_trap_off;

BOOLEAN vga_card_is_banshee(void) { return g_bns_on; }

/* tile geometry (86Box banshee_ext_outl Init_lfbMemoryConfig) */
static UINT32 tile_base(void)         { return (B.lfbMemoryConfig & 0x1fff) << 12; }
static UINT32 tile_stride_shift(void) { return 10 + ((B.lfbMemoryConfig >> 13) & 7); }
static UINT32 tile_x_real(void)       { return ((B.lfbMemoryConfig >> 16) & 0x7f) * 128 * 32; }

/* ---- logging: a register's value on change, bounded ---- */
static void bns_log(const char *name, UINT32 old, UINT32 val)
{
    static UINT32 n;
    if (old == val || n >= 400) return;
    if (++n == 400) serial_print("[banshee] (register log capped)\n");
    serial_printf("[banshee] %a %x -> %x\n", name, (UINT64)old, (UINT64)val);
}

/* ================================================================== */
/* status (86Box banshee_status — engines idle: no 2D/3D yet)          */
/* ================================================================== */
static UINT32 bns_status(void)
{
    if (g_engine) {
        s3v_vsync_observe();                 /* §vsync-lazy — a late retrace tick's swap lands before the guest reads */
        return bcore_status();               /* 86Box banshee_status — FIFO · busy · swaps · retrace */
    }
    /* FIFO free entries 1Fh (b4-0) · no busy (b10-7) · swap count 0 (b30-28) ·
     * b6 = «not in vertical retrace» (86Box `!(svga->cgastat & 8)`). */
    return 0x1fu | (vga_vretrace_now() ? 0 : 0x40u);
}

/* ================================================================== */
/* The register file — 32-bit (86Box banshee_ext_outl / _inl)         */
/* ================================================================== */
/* BANSHEE_WHO=1 — debug: which guest process / user-mode call chain asked for a display-mode write
 * (vidScreenSize).  32-bit non-PAE Windows XP SP3 offsets only: KPCR (FS) +124 CurrentThread · KTHREAD +44
 * Process · +134 TrapFrame · EPROCESS +174 ImageFileName · +1b0 Peb · KTRAP_FRAME +60 Ebp · +68 Eip · +74 HardwareEsp ·
 * PEB +0c Ldr · PEB_LDR_DATA +0c InLoadOrderModuleList · LDR entry +18 DllBase · +20 SizeOfImage · +2c BaseDllName.
 * Prints user-stack dwords that fall inside a loaded module as «module+offset» (a raw scan, not an unwind). */
static BOOLEAN who_lin(UINT32 lin, void *buf, UINT32 n)
{
    UINT8 *b = buf;
    UINT64 cr0 = vcpu_cr0(vcpu), cr3 = vcpu_cr3(vcpu), cr4 = vcpu_cr4(vcpu);
    for (UINT32 i = 0; i < n; i++) {
        UINT32 l = lin + i, pa;
        if (!(cr0 & 0x80000000u)) pa = l;
        else if (cr4 & 0x20) return FALSE;
        else {
            UINT32 pde = mem_read32((UINT32)(cr3 & 0xFFFFF000u) + (l >> 22) * 4);
            if (!(pde & 1)) return FALSE;
            if ((pde & 0x80) && (cr4 & 0x10)) pa = (pde & 0xFFC00000u) | (l & 0x3FFFFF);
            else {
                UINT32 pte = mem_read32((pde & 0xFFFFF000u) + ((l >> 12) & 0x3FF) * 4);
                if (!(pte & 1)) return FALSE;
                pa = (pte & 0xFFFFF000u) | (l & 0xFFF);
            }
        }
        b[i] = mem_read8(pa);
    }
    return TRUE;
}
static UINT32 who_r32(UINT32 lin) { UINT32 v = 0; who_lin(lin, &v, 4); return v; }
static void bns_who(const char *what, UINT32 val)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("BANSHEE_WHO"); on = e && *e == '1'; }
    if (!on || !vcpu) return;
    UINT32 fs = (UINT32)vcpu_seg_base(vcpu, VM_SEG_FS), eip = (UINT32)vcpu_rip(vcpu);
    UINT32 th = who_r32(fs + 0x124), pr = who_r32(th + 0x44), tf = who_r32(th + 0x134), peb = who_r32(pr + 0x1b0);
    char name[17] = { 0 };
    who_lin(pr + 0x174, name, 16);
    UINT32 ueip = who_r32(tf + 0x68), uesp = who_r32(tf + 0x74), uebp = who_r32(tf + 0x60);
    serial_printf("[bns-who] %s=%x · 커널 EIP %x · 프로세스 «%s» · 스레드 %x · 사용자 EIP %x ESP %x EBP %x\n",
                  what, (UINT64)val, (UINT64)eip, name, (UINT64)th, (UINT64)ueip, (UINT64)uesp, (UINT64)uebp);
    /* module table */
    struct { UINT32 base, size; char nm[40]; } mod[96]; int nm = 0;
    UINT32 ldr = who_r32(peb + 0x0c), head = ldr + 0x0c, e = who_r32(head);
    while (peb && e && e != head && nm < 96) {
        UINT32 base = who_r32(e + 0x18), size = who_r32(e + 0x20);
        UINT16 len = 0; who_lin(e + 0x2c, &len, 2); UINT32 buf = who_r32(e + 0x30);
        UINT16 w[39] = { 0 }; UINT32 nch = len / 2 > 38 ? 38 : len / 2; who_lin(buf, w, nch * 2);
        for (UINT32 i = 0; i < nch; i++) mod[nm].nm[i] = w[i] < 128 ? (char)w[i] : '?';
        mod[nm].nm[nch] = 0; mod[nm].base = base; mod[nm].size = size; nm++;
        e = who_r32(e);
    }
    #define WHO_SYM(a) do { for (int m_ = 0; m_ < nm; m_++) if ((a) - mod[m_].base < mod[m_].size) { \
        serial_printf(" %s+%x", mod[m_].nm, (UINT64)((a) - mod[m_].base)); break; } } while (0)
    serial_printf("[bns-who]   사용자 EIP:"); WHO_SYM(ueip); serial_printf("\n[bns-who]   스택:");
    for (UINT32 i = 0, hits = 0; i < 1024 && hits < 28; i++) {
        UINT32 v; if (!who_lin(uesp + i * 4, &v, 4)) break;
        for (int m = 0; m < nm; m++) if (v - mod[m].base < mod[m].size) {
            serial_printf(" [%x]%s+%x", (UINT64)(i * 4), mod[m].nm, (UINT64)(v - mod[m].base)); hits++; break; }
    }
    serial_printf("\n");
    #undef WHO_SYM
}

static UINT32 g_start_said;       /* vidDesktopStartAddr lines since the last screen size */
#define W(field, name) do { bns_log(name, B.field, val); B.field = val; } while (0)

static void bns_ext_outl(UINT32 off, UINT32 val)
{
    switch (off & 0xfc) {
    case Init_pciInit0:        W(pciInit0, "pciInit0"); vga_vint_update(); break;   /* b18 — the VGA vsync IRQ gate */
    case Init_lfbMemoryConfig:
        W(lfbMemoryConfig, "lfbMemoryConfig");
        if (g_engine) bcore_lfb_memory_config(val);
        vbe_lfb_reeval();
        break;
    case Init_miscInit0:       W(miscInit0, "miscInit0"); if (g_engine) bcore_misc_init0(val); break;
    case Init_miscInit1:       W(miscInit1, "miscInit1"); break;
    case Init_dramInit0:       W(dramInit0, "dramInit0"); break;
    case Init_dramInit1:       W(dramInit1, "dramInit1"); break;
    case Init_agpInit0:        W(agpInit0, "agpInit0"); break;
    case Init_2dCommand:       W(command_2d, "2dCommand"); break;
    case Init_2dSrcBaseAddr:   W(srcBaseAddr_2d, "2dSrcBaseAddr"); break;
    case Init_vgaInit0:
        W(vgaInit0, "vgaInit0");
        /* b2: 8-bit RAMDAC (86Box svga_set_ramdac_type) — the same DAC width VBE's
         * DISPI 8BIT flag sets on the basic card. */
        vs.dac_shift = (val & (1u << 2)) ? 0 : 2;
        vga_retime("banshee_vgaInit0");
        break;
    case Init_vgaInit1:                                            /* b9-0 / b19-10 write / read bank (32 KB) */
        W(vgaInit1, "vgaInit1");
        banshee_bank_update();
        break;
    case PLL_pllCtrl0:         W(pllCtrl0, "pllCtrl0"); vga_retime("banshee_pllCtrl0"); break;
    case PLL_pllCtrl1:         W(pllCtrl1, "pllCtrl1"); break;
    case PLL_pllCtrl2:         W(pllCtrl2, "pllCtrl2"); break;
    case DAC_dacMode:          W(dacMode, "dacMode"); break;
    case DAC_dacAddr:          B.dacAddr = val & 0x1ff; break;
    case DAC_dacData:
        /* The CLUT keeps the 24 bits written — the driver reads every entry back and rewrites it
         * until it matches (Win98 driver 4.12: 0x575757 read back as 0x555555 looped).  0-255 is
         * also the VGA DAC (86Box: one pallook for 3C9 and dacData), so the VGA side gets its
         * nearest DAC value. */
        B.clut[B.dacAddr] = val & 0xffffff;
        if (B.dacAddr < 256) {
            UINT8 r = (UINT8)(val >> 16), g = (UINT8)(val >> 8), b = (UINT8)val;
            if (vs.dac_shift) { r >>= 2; g >>= 2; b >>= 2; }
            vs.pel.data[B.dacAddr].red = r; vs.pel.data[B.dacAddr].green = g; vs.pel.data[B.dacAddr].blue = b;
        }
        break;
    case Video_maxRgbDelta:    W(maxRgbDelta, "maxRgbDelta"); break;
    case Video_vidProcCfg:     W(vidProcCfg, "vidProcCfg"); vga_retime("banshee_vidProcCfg"); break;
    case Video_hwCurPatAddr:   B.hwCurPatAddr = val; break;
    case Video_hwCurLoc:       B.hwCurLoc = val; break;
    case Video_hwCurC0:        B.hwCurC0 = val; break;
    case Video_hwCurC1:        B.hwCurC1 = val; break;
    case Video_vidSerialParallelPort:
        B.vidSerialParallelPort = val;
        /* DDC: the card drives the open-collector lines; the monitor answers on SDA.
         * (86Box drives its i2c_gpio regardless of DDC_EN; the read side below is gated.) */
        ddc_lines((val & VIDSERIAL_DDC_DCK_W) != 0, (val & VIDSERIAL_DDC_DDA_W) != 0);
        break;
    case Video_vidChromaKeyMin:            B.vidChromaKeyMin = val; break;
    case Video_vidChromaKeyMax:            B.vidChromaKeyMax = val; break;
    case Video_vidScreenSize:              bns_who("vidScreenSize", val); if (B.vidScreenSize != val) g_start_said = 0; W(vidScreenSize, "vidScreenSize"); if (g_engine) bcore_screen_size(val); break;
    case Video_vidOverlayStartCoords:      B.ovlStart = val; break;
    case Video_vidOverlayEndScreenCoords:  B.ovlEnd = val; break;
    case Video_vidOverlayDudx:             B.ovlDudx = val & 0xffffff; break;
    case Video_vidOverlayDudxOffsetSrcWidth: B.ovlDudxOffsetSrcWidth = val; break;
    case Video_vidOverlayDvdy:             B.ovlDvdy = val & 0xffffff; break;
    case Video_vidOverlayDvdyOffset:       B.ovlDvdyOffset = val; break;
    case Video_vidDesktopStartAddr:        val &= 0xffffff;
        /* a program that flips pages writes it every frame (Voodoo3 Glide · DirectDraw): the first 8 per screen size, unless traced */
        if (B.vidDesktopStartAddr != val && (g_trace > 0 || g_start_said < 8)) {
            bns_log("vidDesktopStartAddr", B.vidDesktopStartAddr, val);
            if (++g_start_said == 8 && g_trace <= 0) serial_printf("[banshee] vidDesktopStartAddr: page flips -- no more of these until the screen size changes\n");
        }
        B.vidDesktopStartAddr = val;
        break;
    case Video_vidDesktopOverlayStride:    W(vidDesktopOverlayStride, "vidDesktopOverlayStride"); break;
    default: break;                        /* status · strapInfo read-only; 0xB0-0xDF take no dword (86Box) */
    }
}

static UINT32 bns_ext_inl(UINT32 off)
{
    switch (off & 0xfc) {
    case Init_status:          return bns_status();
    case Init_pciInit0:        return B.pciInit0;
    case Init_lfbMemoryConfig: return B.lfbMemoryConfig;
    case Init_miscInit0:       return B.miscInit0;
    case Init_miscInit1:       return B.miscInit1;
    case Init_dramInit0:       return B.dramInit0;
    case Init_dramInit1:       return B.dramInit1;
    case Init_agpInit0:        return B.agpInit0;
    case Init_vgaInit0:        return B.vgaInit0;
    case Init_vgaInit1:        return B.vgaInit1;
    case Init_2dCommand:       return B.command_2d;
    case Init_2dSrcBaseAddr:   return B.srcBaseAddr_2d;
    /* 86Box answers 0x40 for every model («8 MB SGRAM, PCI, IRQ enabled, 32kB BIOS»);
     * spec §21: b6 = 16 Mb SGRAM chips, b10 = SDRAM.  A real V3 2000's strap word is not at
     * hand — kept the oracle's value so its ROM takes the same POST path (V1 open item). */
    case Init_strapInfo:       return bns_strap();         /* V7: + AGP Enable · 66 MHz behind the AGP bridge */
    case PLL_pllCtrl0:         return B.pllCtrl0;
    case PLL_pllCtrl1:         return B.pllCtrl1;
    case PLL_pllCtrl2:         return B.pllCtrl2;
    case DAC_dacMode:          return B.dacMode;
    case DAC_dacAddr:          return B.dacAddr;
    case DAC_dacData:          return B.clut[B.dacAddr];
    case Video_vidProcCfg:     return B.vidProcCfg;
    case Video_hwCurPatAddr:   return B.hwCurPatAddr;
    case Video_hwCurLoc:       return B.hwCurLoc;
    case Video_hwCurC0:        return B.hwCurC0;
    case Video_hwCurC1:        return B.hwCurC1;
    case Video_vidSerialParallelPort: {
        UINT32 r = B.vidSerialParallelPort & ~(VIDSERIAL_DDC_DCK_R | VIDSERIAL_DDC_DDA_R |
                                               VIDSERIAL_I2C_SCK_R | VIDSERIAL_I2C_SDA_R);
        if (B.vidSerialParallelPort & VIDSERIAL_DDC_EN) {
            if (ddc_scl_in()) r |= VIDSERIAL_DDC_DCK_R;
            if (ddc_sda_in()) r |= VIDSERIAL_DDC_DDA_R;
        }
        /* The second I²C bus (TV encoder on some boards) has nothing on it: the lines
         * read back what the card drives (86Box i2c_gpio with no device). */
        if (B.vidSerialParallelPort & VIDSERIAL_I2C_EN) {
            if (B.vidSerialParallelPort & VIDSERIAL_I2C_SCK_W) r |= VIDSERIAL_I2C_SCK_R;
            if (B.vidSerialParallelPort & VIDSERIAL_I2C_SDA_W) r |= VIDSERIAL_I2C_SDA_R;
        }
        return r;
    }
    case Video_vidChromaKeyMin:            return B.vidChromaKeyMin;
    case Video_vidChromaKeyMax:            return B.vidChromaKeyMax;
    case Video_vidScreenSize:              return B.vidScreenSize;
    case Video_vidOverlayStartCoords:      return B.ovlStart;
    case Video_vidOverlayEndScreenCoords:  return B.ovlEnd;
    case Video_vidOverlayDudx:             return B.ovlDudx;
    case Video_vidOverlayDudxOffsetSrcWidth: return B.ovlDudxOffsetSrcWidth;
    case Video_vidOverlayDvdy:             return B.ovlDvdy;
    case Video_vidOverlayDvdyOffset:       return B.ovlDvdyOffset;
    case Video_vidDesktopStartAddr:        return B.vidDesktopStartAddr;
    case Video_vidDesktopOverlayStride:    return B.vidDesktopOverlayStride;
    default:                               return 0xffffffffu;
    }
}

/* ================================================================== */
/* ioBaseAddr (BAR2) — byte / word / dword (86Box banshee_ext_in/out)  */
/* ================================================================== */
static UINT32 io_off(UINT16 port)
{
    return (UINT32)(port - (pci_cfg_read32(g_bns_pci->config, PCI_BAR2) & 0xFF00u)) & 0xFF;
}
static BOOLEAN io_is_vga(UINT32 off) { return off >= 0xB0 && off <= 0xDF; }

/* 0xB0-0xDF = the VGA ports 3B0-3DF (the core applies the 3Bx/3Dx mono/colour rule). */
static UINT8 vga_fwd_in(UINT32 off)
{
    ioport_read8_fn f = ioport_get_read8((UINT16)(0x300 + off));
    return f ? f((UINT16)(0x300 + off)) : 0xFF;
}
static void vga_fwd_out(UINT32 off, UINT8 v)
{
    ioport_write8_fn f = ioport_get_write8((UINT16)(0x300 + off));
    if (f) f((UINT16)(0x300 + off), v);
}

static UINT8 bns_io_read8(UINT16 port)
{
    UINT32 off = io_off(port);
    if (io_is_vga(off)) return vga_fwd_in(off);
    if (off < 4) { RF_SYNC(); UINT32 s_ = bns_status(); if (!off) poll_note(s_); return (UINT8)(s_ >> ((off & 3) * 8)); }   /* the only byte-readable register */
    return 0xFF;
}
static void bns_io_write8(UINT16 port, UINT8 v)
{
    UINT32 off = io_off(port);
    if (io_is_vga(off)) vga_fwd_out(off, v);
    /* other registers take dwords only (86Box: «bad banshee_ext_out») */
}
/* No word handler in 86Box: its I/O layer splits a word into two bytes. */
static UINT16 bns_io_read16(UINT16 port)  { return (UINT16)(bns_io_read8(port) | (bns_io_read8((UINT16)(port + 1)) << 8)); }
static void   bns_io_write16(UINT16 port, UINT16 v) { bns_io_write8(port, (UINT8)v); bns_io_write8((UINT16)(port + 1), (UINT8)(v >> 8)); }
static UINT32 bns_io_read32(UINT16 port)  { RF_SYNC(); UINT32 v = bns_ext_inl(io_off(port)); if (!io_off(port)) poll_note(v); if (io_off(port) || g_trace == 2) trc("ir", io_off(port), v, 4); return v; }
static void   bns_io_write32(UINT16 port, UINT32 v) { RF_SYNC(); trc("iw", io_off(port), v, 4); bns_ext_outl(io_off(port), v); }

/* ================================================================== */
/* memBaseAddr0 — register space (86Box banshee_reg_read / reg_write)  */
/* ================================================================== */
/* The whole register space goes to the engine side (86Box banshee_reg_read / reg_write), which
 * calls back for its I/O-remap part (the init / video registers, below). */
UINT32 bcore_host_ext_inl(UINT32 off)            { return bns_ext_inl(off); }
void   bcore_host_ext_outl(UINT32 off, UINT32 v) { bns_ext_outl(off, v); }
int    bcore_host_vretrace(void)                 { return vga_vretrace_now() ? 1 : 0; }

/* §qword-bytes (as voodoo.c's add-on window): the bus hands an 8-byte store (the D3D HAL and Glide write
 * CMDFIFO packets and 3D registers with x87/MMX qwords) to a device byte by byte.  The card has no byte
 * path in 86Box, where such a store arrives as two dwords — so whole dwords are put back together and
 * handed on as dword stores.  Dropping the bytes lost CMDFIFO words: the out-of-order hole count never
 * reached 0, the swap packet behind them never ran and the dxdiag Direct3D HAL test froze on its first
 * frames (V4).  A byte that never completes a dword is still ignored, as before. */
typedef struct { UINT32 addr, val, mask; } bns_qb_t;
static bns_qb_t g_qb_reg, g_qb_lfb;
static BOOLEAN bns_qb_byte(bns_qb_t *q, UINT32 addr, UINT32 val, UINT32 *dw, UINT32 *dv)
{
    const UINT32 a = addr & ~3u, sh = (addr & 3u) * 8u;
    if (a != q->addr || !q->mask) { q->addr = a; q->val = 0; q->mask = 0; }
    q->val  = (q->val & ~(0xFFu << sh)) | ((val & 0xFFu) << sh);
    q->mask |= 1u << (addr & 3u);
    if (q->mask != 0xFu) return FALSE;
    q->mask = 0; *dw = a; *dv = q->val;
    return TRUE;
}

static UINT32 JIT_ABI bns_reg_read(void *ctx, UINT32 addr, UINT32 size)
{
    (void)ctx;
    RF_SYNC();
    UINT32 a = addr & ~3u;
    UINT32 v = g_engine ? bcore_reg_readl(a)
             : ((a & 0x1f00000) == 0 && !(a & 0x80000)) ? bns_ext_inl(a & 0xff) : 0xffffffffu;
    if (g_trace == 2 || ((a & 0x1f003fc) != 0x100000 && (a & 0x1f003fc) != 0x200000 && a != 0)) trc("mr", addr, v, size);
    if (!a && g_engine) poll_note(v);                             /* BNS_POLL_STATS — MMIO 상태 (e6000000+0) */
    if (size == 4) return v;
    if (size == 2) return (v >> (8 * (addr & 2))) & 0xffff;      /* 86Box reg_readw */
    return (v >> (8 * (addr & 3))) & 0xff;
}
static void JIT_ABI bns_reg_write(void *ctx, UINT32 addr, UINT32 val, UINT32 size)
{
    (void)ctx;
    if (g_rf < 0) rf_decide();
    RF_SYNC();
    trc("mw", addr, val, size);
    if (size == 1) {                                             /* 86Box reg_write: dropped — but §qword-bytes */
        UINT32 dw, dv;
        if (!bns_qb_byte(&g_qb_reg, addr, val, &dw, &dv)) return;
        addr = dw; val = dv; size = 4;
    }
    if (!g_engine) {
        if (size == 4 && (addr & 0x1f00000) == 0 && !(addr & 0x80000)) bns_ext_outl(addr & 0xff, val);
        return;
    }
    if (size == 2) { bcore_reg_writew(addr, (UINT16)val); return; }
    bcore_reg_writel(addr, val);
    /* CMDFIFO base / size moved: the linear window's trapped part follows (cmdBaseAddr/Size 0/1) */
    if ((addr & 0x1f00000) == 0 && (addr & 0x80000)) {
        UINT32 r = addr & 0x1fc;
        if (r == 0x20 || r == 0x24 || r == 0x50 || r == 0x54) vbe_lfb_reeval();
    }
}

static void reg_space_update(void)
{
    const UINT8 *c = g_bns_pci->config;
    UINT64 base = pci_cfg_read32(c, PCI_BAR0) & 0xFE000000u;
    BOOLEAN on  = (c[PCI_COMMAND] & PCI_CMD_MEMORY) && window_ok(base);
    if (on && g_reg_lo >= 0 && base == g_reg_base) return;
    if (g_reg_lo >= 0) { mmio_unregister(g_reg_lo); g_reg_lo = -1; }
    if (g_reg_hi >= 0) { mmio_unregister(g_reg_hi); g_reg_hi = -1; }
    if (!on) return;
    /* 0-7FFFFF and C00000-1FFFFFF (86Box reg_mapping_low/high — «Windows 2000 puts the BIOS
     * ROM in between these two areas»). */
    g_reg_lo   = mmio_register(base,            0x800000,  0,        NULL, bns_reg_read, bns_reg_write);
    g_reg_hi   = mmio_register(base + 0xC00000, 0x1400000, 0xC00000, NULL, bns_reg_read, bns_reg_write);
    g_reg_base = base;
    serial_printf("[banshee] register space @%lx\n", base);
}

/* ================================================================== */
/* memBaseAddr1 — the linear window                                    */
/* ================================================================== */
/* VRAM offset of LFB offset `a` (86Box banshee_read/write_linear: decode mask, then the tiled
 * remap above the tile base).  ≥ the VRAM size = nothing answers. */
static UINT32 lfb_to_vram(UINT32 a)
{
    a &= BANSHEE_DECODE_MASK;
    UINT32 tb = tile_base();
    if (a >= tb) {
        UINT32 sh = tile_stride_shift();
        UINT32 r  = a - tb;
        UINT32 x  = r & ((1u << sh) - 1u), y = r >> sh;
        a = tb + (x & 127) + ((x >> 7) * 128 * 32) + ((y & 31) * 128) + (y >> 5) * tile_x_real();
    }
    return a;
}

/* §tile-split — an access that runs past the end of a 128-byte tile column continues in the NEXT
 * column, not on the next row of this one: remap byte by byte.  86Box splits an unaligned dword
 * into two words, each remapped (banshee_write_linear_l); remapping only the first byte put the
 * tail on the row below and left a 1-pixel stale column at every 64 px (16 bpp) where DH4PK's
 * software cursor restores its background (XP · Voodoo3, 12-15 · Pandemonium shows the same pattern,
 * not checked). */
static UINT32 lfb_tile_split(UINT32 addr, UINT32 size)
{
    UINT32 a = addr & BANSHEE_DECODE_MASK;
    return a >= tile_base() && (a & 127u) + size > 128u;
}

BOOLEAN banshee_lfb(UINT64 *base, UINT32 *direct_len)
{
    if (!g_bns_on || !g_bns_pci) return FALSE;
    const UINT8 *c = g_bns_pci->config;
    UINT64 b = pci_cfg_read32(c, PCI_BAR1) & 0xFE000000u;
    if (!(c[PCI_COMMAND] & PCI_CMD_MEMORY) || !window_ok(b)) return FALSE;
    UINT32 tb = tile_base();
    UINT32 dl = tb < vs.memsize ? (tb & ~0xFFFu) : vs.memsize;
    *base = b;
    *direct_len = dl;
    return TRUE;
}

static UINT32 JIT_ABI bns_lfb_read(void *ctx, UINT32 addr, UINT32 size)
{
    (void)ctx;
    UINT32 v = lfb_to_vram(addr), r = 0, split = lfb_tile_split(addr, size);
    for (UINT32 i = 0; i < size; i++) {
        UINT32 b = split ? lfb_to_vram(addr + i) : v + i;
        r |= (UINT32)(b < vs.memsize ? vs.memory[b] : 0xFF) << (8 * i);
    }
    return r;
}
static void JIT_ABI bns_lfb_write(void *ctx, UINT32 addr, UINT32 val, UINT32 size)
{
    (void)ctx;
    UINT32 v = lfb_to_vram(addr), split = lfb_tile_split(addr, size);
    for (UINT32 i = 0; i < size; i++) {
        UINT32 b = split ? lfb_to_vram(addr + i) : v + i;
        if (b < vs.memsize) vs.memory[b] = (UINT8)(val >> (8 * i));
    }
    /* 86Box banshee_write_linear_l — a dword store may feed the CMDFIFO (an unaligned dword is two
     * word stores there, and words do not) · bytes that complete a dword count as one (§qword-bytes) */
    if (!g_engine) return;
    if (size == 1) {
        UINT32 dw, dv;
        if (!bns_qb_byte(&g_qb_lfb, addr, val, &dw, &dv)) return;
        UINT32 vd = lfb_to_vram(dw);
        if (vd < vs.memsize) bcore_lfb_written(vd);
        return;
    }
    if (size == 4 && !(addr & 3) && v < vs.memsize) bcore_lfb_written(v);
}

/* §lfb-cmdfifo — a CMDFIFO in VRAM is fed by stores through the linear window (86Box
 * banshee_write_linear_l), so its pages are carved out of the direct slot: an MMIO region +
 * no-access pages (the Cirrus §clmmio-pciaddr way; on KVM a hole range in the region slot).
 * Everything else stays direct.  Called after the slot is (re)installed and whenever a
 * CMDFIFO base / size moves. */
static struct { int h; UINT64 lo, hi; } g_carve[2] = { { -1, 0, 0 }, { -1, 0, 0 } };
void banshee_lfb_carve(BOOLEAN slot_on, UINT64 slot_base)
{
    rf_decide();
    for (int n = 0; n < 2; n++) {
        UINT64 lo = 0, hi = 0;
        UINT32 cb, ce; UINT32 dl = 0; UINT64 b = 0;
        if (g_rf <= 0 && slot_on && g_engine && bcore_cmdfifo_range(n, &cb, &ce) && banshee_lfb(&b, &dl) && b == slot_base) {
            UINT32 a = cb & ~0xFFFu, e = (ce + 0xFFFu) & ~0xFFFu;
            if (e > dl) e = dl;
            if (a < e) { lo = slot_base + a; hi = slot_base + e; }
        }
        if (lo == g_carve[n].lo && hi == g_carve[n].hi) continue;
        if (g_carve[n].h >= 0) {
            kvm_backend_coalesce_zone(g_carve[n].lo, (UINT32)(g_carve[n].hi - g_carve[n].lo), FALSE);   /* §bns-coalesce */
            mmio_unregister(g_carve[n].h); g_carve[n].h = -1;
            for (UINT64 p = g_carve[n].lo; p < g_carve[n].hi; p += GUEST_PAGE_SIZE)
                vm_set_page_perm(vcpu, p, TRUE, TRUE, TRUE);
        }
        g_carve[n].lo = lo; g_carve[n].hi = hi;
        if (lo < hi) {
            g_carve[n].h = mmio_register(lo, hi - lo, (UINT32)(lo - slot_base), NULL, bns_lfb_read, bns_lfb_write);
            for (UINT64 p = lo; p < hi; p += GUEST_PAGE_SIZE)
                vm_set_page_perm(vcpu, p, FALSE, FALSE, FALSE);
            /* §bns-coalesce — on the HV every CMDFIFO store was an exit (Q2: ~2.5 M/s).  The stores feed the engine
             * and return nothing, so they queue in the §hv-coalesce ring; anything the guest reads back (status ·
             * cmdRdPtr · cmdFifoDepth · this window) is an exit, and the ring is drained before it — in order. */
            kvm_backend_coalesce_zone(lo, (UINT32)(hi - lo), TRUE);
            serial_printf("[banshee] CMDFIFO %d carved from the linear window: %lx-%lx\n", (INT64)n, lo, hi);
        }
    }
}

UINT32 banshee_lfb_carves(UINT32 lo[2], UINT32 hi[2], UINT32 len)
{
    UINT32 n = 0;
    for (int k = 0; k < 2; k++) {
        if (g_carve[k].lo >= g_carve[k].hi) continue;
        UINT32 a = (UINT32)(g_carve[k].lo - g_lfb_trap_base), e = (UINT32)(g_carve[k].hi - g_lfb_trap_base);
        if (a >= len) continue;
        if (e > len) e = len;
        lo[n] = a; hi[n] = e; n++;
    }
    if (n == 2 && lo[0] > lo[1]) { UINT32 t = lo[0]; lo[0] = lo[1]; lo[1] = t; t = hi[0]; hi[0] = hi[1]; hi[1] = t; }
    return n;
}

void banshee_lfb_trap_update(UINT64 base, BOOLEAN on)
{
    UINT64 b = 0; UINT32 dl = 0;
    if (on) on = banshee_lfb(&b, &dl);
    if (on && g_lfb_trap >= 0 && b == g_lfb_trap_base && dl == g_lfb_trap_off) return;
    if (g_lfb_trap >= 0) { mmio_unregister(g_lfb_trap); g_lfb_trap = -1; }
    if (!on) return;
    (void)base;
    g_lfb_trap      = mmio_register(b + dl, (UINT64)(BANSHEE_DECODE_MASK + 1u) - dl, dl, NULL,
                                    bns_lfb_read, bns_lfb_write);
    g_lfb_trap_base = b;
    g_lfb_trap_off  = dl;
    serial_printf("[banshee] LFB @%lx: direct %x · trapped %x-%x (tile base %x)\n",
                  b, (UINT64)dl, (UINT64)dl, (UINT64)BANSHEE_DECODE_MASK, (UINT64)tile_base());
}

/* ================================================================== */
/* PCI                                                                 */
/* ================================================================== */
void banshee_select(void)
{
    g_bns_on = TRUE;
    /* power-on values (86Box banshee_init_common: V3 2000 = SDRAM, 16 MB) */
    for (UINTN i = 0; i < sizeof B; i++) ((UINT8 *)&B)[i] = 0;
    B.dramInit0 = 1u << 27;
    B.dramInit1 = 1u << 30;                                    /* SDRAM */
    B.vidSerialParallelPort = VIDSERIAL_DDC_DCK_W | VIDSERIAL_DDC_DDA_W;
}

/* §pci-loaded — the PCI module comes back AFTER the VGA module (snapshot_register prepends; VGA registers
 * later), so at banshee_snap_post_load the BARs can still be this process's firmware values.  The windows that
 * follow a BAR are set again once config space is back: XP's 3dfxvs polled cmdRdPtrL0 (memBaseAddr0 + 8002Ch)
 * through an unregistered register space after a load and died in STOP 0xEA (11-30). */
void banshee_config_loaded(void)
{
    if (!banshee_snap_present()) return;
    reg_space_update();                                                  /* memBaseAddr0 */
    vbe_lfb_reeval();                                                    /* memBaseAddr1 · tile base · CMDFIFO carve */
}

void banshee_pci_setup(pci_device_t *d)
{
    UINT8 *c = d->config;
    rf_decide();   /* §whpx-ramfifo — the backend is up (vmm_main) · before a snapshot load poisons the free slots */
    g_bns_pci = d;   /* §pci-loaded: vga_device.c's hook calls banshee_config_loaded */
    for (UINTN i = 0x10; i < PCI_CONFIG_SIZE; i++) { c[i] = 0; d->writable[i] = 0; }
    pci_cfg_write16(c, PCI_VENDOR_ID, 0x121A);                 /* 3Dfx */
    pci_cfg_write16(c, PCI_DEVICE_ID, 0x0005);                 /* Voodoo3 («Avenger») */
    /* Status: spec §15.4 — b4 New Capabilities = 1 when the ACPI/AGP list is strapped in
     * (the capability pointer below is non-zero); DEVSEL 00.  86Box answers 0 here. */
    pci_cfg_write16(c, PCI_STATUS, 0x0010);
    c[PCI_REVISION_ID] = 0x01;                                 /* 86Box V3 · spec «1 = .35u» */
    c[PCI_CLASS_PROG]  = 0x00;
    pci_cfg_write16(c, PCI_CLASS_DEVICE, 0x0300);
    pci_set_writable(d, PCI_COMMAND, 0x27);                    /* 86Box `val & 0x27` */
    pci_set_writable(d, PCI_COMMAND + 1, 0x00);
    pci_set_writable(d, PCI_LATENCY_TIMER, 0xF8);
    /* memBaseAddr0 / 1: 32 MB each (b31-25).  Spec defaults 0xF8000000 / 0xF8000008 —
     * BAR1 is prefetchable (b3) per the spec; 86Box reads both low bytes as 0. */
    pci_cfg_write32(c, PCI_BAR0, 0xF8000000u);
    pci_cfg_write32(c, PCI_BAR1, 0xF8000008u);
    pci_set_writable(d, PCI_BAR0 + 3, 0xFE);
    pci_set_writable(d, PCI_BAR1 + 3, 0xFE);
    /* ioBaseAddr: 256 bytes of I/O (b31-8). */
    pci_cfg_write32(c, PCI_BAR2, 0x00000001u);
    pci_set_writable(d, PCI_BAR2 + 1, 0xFF);
    pci_set_writable(d, PCI_BAR2 + 2, 0xFF);
    pci_set_writable(d, PCI_BAR2 + 3, 0xFF);
    /* Subsystem 121A:0030 (86Box TYPE_V3_2000). */
    pci_cfg_write16(c, PCI_SUBSYSTEM_VENDOR, 0x121A);
    pci_cfg_write16(c, PCI_SUBSYSTEM_ID,     0x0030);
    c[0x34] = 0x60;                                            /* PCI part: the list starts at ACPI (spec §15.17) */
    /* V7 — the AGP part: the card is the one behind the 82845's AGP bridge.  Spec §15.17/15.26-28 · 86Box values:
     * pointer 54h → AGP cap (ID 02 · next 60h · rev 1.0) · status 1x+2x · 4G · SBA · RQ 7 · command R/W
     * (rate b2:0 · 4G b5 · AGP_EN b8 · SBA b9 · RQ_DEPTH b31:24 — 86Box drops the last onto 5Eh; the spec has it here). */
    g_bns_agp = i845_agp_bridge() && d->parent == i845_agp_bridge();
    if (g_bns_agp) {
        /* the same straps read back in miscInit1 b28:24 (spec: «indicate the value of the strapping registers
         * at boot up») and the PCI status 66 MHz bit (§15.4 «1 for AGP (strapped)») */
        B.miscInit1 = (B.miscInit1 & ~0x1F000000u) | ((bns_strap() & 0x1Fu) << 24);
        pci_cfg_write16(c, PCI_STATUS, 0x0030);
        c[0x34] = 0x54;
        c[0x54] = 0x02; c[0x55] = 0x60; c[0x56] = 0x10; c[0x57] = 0x00;
        c[0x58] = 0x23; c[0x59] = 0x02; c[0x5A] = 0x00; c[0x5B] = 0x07;
        pci_set_writable(d, 0x5C, 0x27);
        pci_set_writable(d, 0x5D, 0x03);
        pci_set_writable(d, 0x5F, 0xFF);
    }
    c[PCI_INTERRUPT_LINE] = 0x05;                              /* spec §15.18 default (IRQ5); firmware rewrites */
    pci_set_writable(d, PCI_INTERRUPT_LINE, 0xFF);
    c[PCI_INTERRUPT_PIN]  = PCI_PIN_INTA;
    /* Min_gnt / Max_lat: spec §15.20-21 hardwired 0 (no bus master); 86Box answers 04 / FF. */
    c[0x40] = 0x01;                                            /* fabID: TSMC (spec §15.22) */
    pci_set_writable(d, 0x40, 0xF0);                           /* b31-4 scratch (spec) */
    for (UINT8 i = 0x41; i <= 0x43; i++) pci_set_writable(d, i, 0xFF);
    for (UINT8 i = 0x50; i <= 0x53; i++) pci_set_writable(d, i, 0xFF);   /* cfgScratch */
    /* ACPI power-management capability (86Box 0x60-0x67: ID 01 · next 0 · PMC 0x0021). */
    c[0x60] = 0x01; c[0x61] = 0x00; c[0x62] = 0x21; c[0x63] = 0x00;
    pci_set_writable(d, 0x64, 0x03);
    pci_set_writable(d, 0x65, 0xFF);
    pci_set_writable(d, 0x66, 0xC0);
    pci_set_writable(d, 0x67, 0xFF);

    pci_register_io_bar(d, 2, 0x100);
    pci_bar_set_read8  (d, 2, bns_io_read8);
    pci_bar_set_write8 (d, 2, bns_io_write8);
    pci_bar_set_read16 (d, 2, bns_io_read16);
    pci_bar_set_write16(d, 2, bns_io_write16);
    pci_bar_set_read32 (d, 2, bns_io_read32);
    pci_bar_set_write32(d, 2, bns_io_write32);
}

void banshee_pci_written(pci_device_t *d, UINT8 reg)
{
    if (reg == 0x5D)                                      /* V7 — the card's AGP_Cmd (rare: the OS's GART service) */
        serial_printf("[banshee] AGP_Cmd = %x\n", (UINT64)pci_cfg_read32(d->config, 0x5C));
    if (reg == PCI_COMMAND || (reg >= PCI_BAR0 && reg < PCI_BAR0 + 4)) reg_space_update();
    if (reg >= PCI_BAR1 && reg < PCI_BAR1 + 4) vbe_lfb_reeval();   /* COMMAND / BAR0: vga_pci_write_cb */
}

/* ================================================================== */
/* VGA-side hooks                                                      */
/* ================================================================== */
UINT8 s3v_isr0_bit7(void);    /* vbe.c — the shared vertical-retrace latch */
UINT8 banshee_isr0(void)
{
    /* 86Box banshee_in 0x3C2: entry 0's R+G+B >= 0x40 → «sensed» (0), else b4; b7 = the
     * vertical-retrace interrupt pending.  (The shared VGA arm uses 0x4E.) */
    UINT32 sum = (UINT32)vs.pel.data[0].red + vs.pel.data[0].green + vs.pel.data[0].blue;
    return (UINT8)((sum >= 0x40 ? 0x00 : 0x10) | s3v_isr0_bit7());
}

BOOLEAN banshee_vint_gate(void) { return (B.pciInit0 >> 18) & 1u; }

/* ================================================================== */
/* The display side (V2) — read by vga_regs.c / vbe_render.c          */
/* ================================================================== */
BOOLEAN banshee_desktop_on(void) { return g_bns_on && (B.vgaInit0 & (1u << 12)); }
BOOLEAN banshee_vidproc_on(void) { return g_bns_on && (B.vidProcCfg & BANSHEE_VIDPROC_ENABLE); }
BOOLEAN banshee_2x_mode(void)    { return banshee_desktop_on() && (B.vidProcCfg & BANSHEE_2X_MODE); }

void banshee_desktop(banshee_desktop_t *d)
{
    static const UINT8 bpp_of[8] = { 8, 16, 24, 32, 8, 16, 24, 32 };   /* 4-7: 86Box fatal() — taken as 0-3 */
    UINT32 st = B.vidDesktopOverlayStride & 0x3fff;
    d->start   = B.vidDesktopStartAddr;
    d->vidproc = B.vidProcCfg;
    d->bpp     = bpp_of[(B.vidProcCfg >> 18) & 7];
    /* tiled: stride in 128-byte tile columns → a band of 32 rows is stride*128*32 bytes
     * (86Box desktop_stride_tiled) */
    d->stride  = (B.vidProcCfg & BANSHEE_DESK_TILE) ? st * 128u * 32u : st;
    d->cur_pat = B.hwCurPatAddr; d->cur_loc = B.hwCurLoc;
    d->cur_c0  = B.hwCurC0;      d->cur_c1  = B.hwCurC1;
}

/* §banshee-ovl — the overlay registers, read once per frame (spec §11.1.19-24: end coordinates inclusive ·
 * offsets 0.19 · steps 0.20).  86Box takes size = end − start + 1 only when the END register is written last
 * (a start write sets end − start) and ignores the two initial offsets. */
void banshee_overlay(banshee_overlay_t *o)
{
    const UINT32 sx = B.ovlStart & 0xfffu, sy = (B.ovlStart >> 12) & 0xfffu;
    const UINT32 ex = B.ovlEnd & 0xfffu,   ey = (B.ovlEnd >> 12) & 0xfffu;
    o->x = sx; o->y = sy;
    o->w = ex >= sx ? ex - sx + 1u : 0u;
    o->h = ey >= sy ? ey - sy + 1u : 0u;
    o->on = g_bns_on && g_engine && (B.vidProcCfg & BANSHEE_OVL_ENA) && o->w && o->h;
    o->addr  = g_engine ? bcore_overlay_addr() : 0u;
    o->pitch = (B.vidDesktopOverlayStride >> 16) & 0x7fffu;            /* 86Box VID_STRIDE_OVERLAY_MASK */
    if (B.vidProcCfg & BANSHEE_OVL_TILE) o->pitch *= 128u * 32u;
    o->fmt       = (B.vidProcCfg >> 21) & 7u;
    o->src_bytes = (B.ovlDudxOffsetSrcWidth >> 19) & 0x1fffu;
    o->dudx  = B.ovlDudx & 0xfffffu;
    o->dudx0 = (B.ovlDudxOffsetSrcWidth & 0x7ffffu) << 1;
    o->dvdy  = B.ovlDvdy & 0xfffffu;
    o->dvdy0 = (B.ovlDvdyOffset & 0x7ffffu) << 1;
    o->ckey_min = B.vidChromaKeyMin; o->ckey_max = B.vidChromaKeyMax;
}

/* Vertical retrace (vbe.c): the engine's swap bookkeeping, once per retrace (86Box banshee_vsync_callback). */
void banshee_vsync(UINT32 n)
{
    if (!g_bns_on || !g_engine) return;
    if (n > 256u) n = 256u;             /* a late catch-up: past the longest swap interval (8 bits) nothing more moves */
    while (n--) bcore_vsync();
}

UINT32 vga_dac8_rgb(UINT32 idx);   /* below */
UINT32 banshee_clut(UINT32 idx) { return B.clut[idx & 511]; }
const UINT32 *banshee_clut_table(void) { return B.clut; }
/* 3C9 completed an entry (vga_regs.c): the CLUT's copy follows (86Box svga_out 0x3C9 → pallook). */
void banshee_pel_written(UINT32 idx)
{
    if (!g_bns_on) return;
    B.clut[idx & 255] = vga_dac8_rgb(idx & 255);
}
/* VGA DAC entry → 0x00RRGGBB at the current DAC width (vga_state.h vga_dac8). */
UINT32 vga_dac8_rgb(UINT32 idx)
{
    return (vga_dac8(vs.pel.data[idx].red) << 16) | (vga_dac8(vs.pel.data[idx].green) << 8) |
            vga_dac8(vs.pel.data[idx].blue);
}

/* pllCtrl0: f = 14.318184 MHz * (N + 2) / ((M + 2) * 2^K) — K b1-0 · M b7-2 · N b15-8
 * (86Box banshee_recalctimings). */
UINT32 banshee_pll_hz(void)
{
    UINT32 k = B.pllCtrl0 & 3u, m = (B.pllCtrl0 >> 2) & 0x3fu, n = (B.pllCtrl0 >> 8) & 0xffu;
    return (UINT32)(((UINT64)14318184u * (n + 2u)) / ((m + 2u) << k));
}

/* CR1A: b0 HT8 · b2 HDE8 · b4 HBS8 · b6 HRS8 → S3 CR5D: b0 HT8 · b1 HDE8 · b2 HBS8 · b4 HRS8.
 * CR1B: b0 VT10 · b2 VDE10 · b4 VBS10 · b6 VRS10 → S3 CR5E: b0 VT10 · b1 VDE10 · b2 VBS10 · b4 VRS10.
 * (86Box banshee_recalctimings; the S3 side is vga_regs.c §crtc-ext.) */
UINT8 banshee_ovf_h(void)
{
    UINT8 a = vs.CRTC.reg[0x1A];
    return (UINT8)((a & 0x01) | ((a & 0x04) >> 1) | ((a & 0x10) >> 2) | ((a & 0x40) >> 2));
}
UINT8 banshee_ovf_v(void)
{
    UINT8 a = vs.CRTC.reg[0x1B];
    return (UINT8)((a & 0x01) | ((a & 0x04) >> 1) | ((a & 0x10) >> 2) | ((a & 0x40) >> 2));
}

UINT32 banshee_write_bank(void) { return g_bns_on ? (B.vgaInit1 & 0x3ffu) << 15 : 0; }
UINT32 banshee_read_bank(void)  { return g_bns_on ? ((B.vgaInit1 >> 10) & 0x3ffu) << 15 : 0; }


/* ================================================================== */
/* Snapshot (V6) — block [5] of the VGA module                         */
/* ================================================================== */
/* The VGA module carries the VRAM and the VGA core; this block carries the rest of the card — the
 * register file B (CLUT included) and the 86Box engine (voodoo_t at rest + banshee_t).  It rides in the
 * VGA payload rather than a module of its own: module load order is the reverse of registration and
 * this card registers late, so a module of its own would load before the PCI config it maps from.  The
 * VGA load ends by re-deriving every mapping (banshee_snap_post_load). */
#define BNS_SNAP_MAGIC 0x48534E42u   /* 'BNSH' */
typedef struct { UINT32 magic, size, b_bytes, core_bytes; } bns_snap_hdr_t;
extern UINT32      bcore_snap_size(void);
extern int         bcore_snap_save(int (*put)(void *, const void *, UINT32), void *ctx);
extern int         bcore_snap_load(int (*get)(void *, void *, UINT32), void *ctx);
extern const char *bcore_snap_why(void);
static int bns_put(void *f, const void *p, UINT32 n) { return EFI_ERROR(meta_write((meta_file_t *)f, p, n)) ? -1 : 0; }
static int bns_get(void *f, void *p, UINT32 n)
{
    UINTN got = 0;
    EFI_STATUS st = meta_read((meta_file_t *)f, p, n, &got);
    return (EFI_ERROR(st) || got != n) ? -1 : 0;
}
BOOLEAN banshee_snap_present(void) { return g_bns_on && g_engine; }
/* vga_device.c, around its VRAM write — the engine at rest first (bcore_snap_vram) */
extern void bcore_snap_vram(int before);
void banshee_snap_vram(BOOLEAN before) { if (banshee_snap_present()) bcore_snap_vram(before ? 1 : 0); }
extern void bcore_snap_load_fence(int end);
void banshee_snap_load_fence(BOOLEAN end) { if (banshee_snap_present()) bcore_snap_load_fence(end ? 1 : 0); }
UINT32 banshee_snap_size(void)
{
    return banshee_snap_present() ? (UINT32)sizeof(bns_snap_hdr_t) + (UINT32)sizeof B + bcore_snap_size() : 0;
}
EFI_STATUS banshee_snap_save(meta_file_t *f)
{
    if (!banshee_snap_present()) return EFI_SUCCESS;
    bns_snap_hdr_t h = { BNS_SNAP_MAGIC, banshee_snap_size(), (UINT32)sizeof B, bcore_snap_size() };
    if (bns_put(f, &h, sizeof h)) return EFI_DEVICE_ERROR;
    /* the engine first: bringing it to rest runs the CMDFIFO packets still queued, and a packet may write
     * the I/O-remap registers — B is taken after that */
    if (bcore_snap_save(bns_put, f)) return EFI_DEVICE_ERROR;
    banshee_regs_t b = B;
    return bns_put(f, &b, sizeof b) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}
/* `avail` = bytes left in the VGA payload at the block.  FALSE + not consumed = not our block. */
EFI_STATUS banshee_snap_load(meta_file_t *f, UINT64 avail, BOOLEAN *taken)
{
    *taken = FALSE;
    const UINT64 at = meta_tell(f);
    bns_snap_hdr_t h;
    if (avail < sizeof h || bns_get(f, &h, sizeof h) || h.magic != BNS_SNAP_MAGIC || h.size > avail) {
        meta_seek(f, at);
        return EFI_SUCCESS;
    }
    *taken = TRUE;
    if (!banshee_snap_present()) {
        serial_print("[SNAP] ★ Voodoo3 block in the file, but this machine's card is not a Voodoo3 — skipped\n");
        return meta_seek(f, at + h.size);
    }
    if (h.b_bytes != sizeof B || h.core_bytes != bcore_snap_size() || h.size != banshee_snap_size()) {
        serial_printf("[SNAP] Reject: Voodoo3 block %d/%d B, this build %d/%d B\n",
                      (INT64)h.b_bytes, (INT64)h.core_bytes, (INT64)sizeof B, (INT64)bcore_snap_size());
        return EFI_COMPROMISED_DATA;
    }
    if (bcore_snap_load(bns_get, f)) {
        serial_printf("[SNAP] Reject: Voodoo3 engine — %a\n", (UINT64)(UINTN)bcore_snap_why());
        return EFI_COMPROMISED_DATA;
    }
    banshee_regs_t b;
    if (bns_get(f, &b, sizeof b)) return EFI_END_OF_FILE;
    B = b;
    g_qb_reg.mask = g_qb_lfb.mask = 0;   /* an 8-byte store is one instruction — nothing pending between two */
    return EFI_SUCCESS;
}
/* After the whole VGA load (its own mappings are back): what B's writes set outside B. */
void banshee_snap_post_load(void)
{
    if (!banshee_snap_present()) return;
    vga_vint_update();                                                   /* pciInit0 b18 */
    ddc_lines((B.vidSerialParallelPort & VIDSERIAL_DDC_DCK_W) != 0, (B.vidSerialParallelPort & VIDSERIAL_DDC_DDA_W) != 0);
    reg_space_update();                                                  /* memBaseAddr0 (PCI module came back) */
    vbe_lfb_reeval();                                                    /* memBaseAddr1 · tile base · CMDFIFO carve */
    banshee_bank_update();                                               /* vgaInit1 */
    vga_retime("banshee_snapshot_load");                                 /* vidProcCfg · pllCtrl0 · vgaInit0 */
    serial_print("[SNAP] Voodoo3: registers + engine restored\n");
}

/* vga_device_init, after the VRAM exists: the 86Box engine over it (V3). */
void banshee_engine_start(void)
{
    static UINT8 *changed;
    if (!g_bns_on || g_engine || !vs.memory) return;
    if (!changed) changed = (UINT8 *)calloc(1, vs.memsize >> 12);   /* 86Box changedvram — written, never read here */
    if (voodoo_banshee_start(vs.memory, vs.memsize, changed) == 0) g_engine = TRUE;
    else serial_print("[banshee] engine did not start — 2D / 3D registers stay dead\n");
}

