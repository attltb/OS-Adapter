/*
 * sysconfig.c — host CPU/cache fact readers for the R4 System
 * Configurations table + the shared brand-string source for the R2
 * upper boot layout.  See sysconfig.h.
 */

#include "sysconfig.h"
#include "cpu.h"
#include "config/ini.h"
#include "config/setup_cfg.h"
#include "tools/tsc.h"
#include "guest/cpuid/cpuid.h"          /* cpuid_compute — the GUEST's CPUID */
#include "guest/cpu/x86/cpu_clock.h"   /* cpu_clock — the GUEST part's clock */
#include "guest/port/com.h"             /* com_decodes — the GUEST's UARTs */
#include "guest/port/lpt.h"             /* lpt_decodes — the GUEST's parallel ports */
#include "guest/pci/pci_emu.h"          /* pci_find_device — the 440FX DRB map */

/* ================================================================== */
/* Small helpers                                                       */
/* ================================================================== */

static UINT32 str_put(char *out, UINT32 cap, const char *s)
{
    UINT32 n = 0;
    if (cap == 0) return 0;
    while (s[n] && n + 1 < cap) { out[n] = s[n]; n++; }
    out[n] = 0;
    return n;
}

/* Hex nibble → ASCII '0'..'9','A'..'F' */
static char hex_nibble(UINT32 v) { v &= 0xF; return (char)(v < 10 ? '0' + v : 'A' + (v - 10)); }

static UINT32 fmt_hex_u32(UINT32 val, UINT32 width, char *out, UINT32 cap)
{
    if (width > 8) width = 8;
    if (width + 1 > cap) return 0;
    for (UINT32 i = 0; i < width; i++)
        out[i] = hex_nibble(val >> ((width - 1 - i) * 4));
    out[width] = 0;
    return width;
}

static UINT32 fmt_dec_u32(UINT32 val, char *out, UINT32 cap)
{
    char tmp[12];
    UINT32 t = 0;
    if (val == 0) tmp[t++] = '0';
    while (val) { tmp[t++] = '0' + (val % 10); val /= 10; }
    UINT32 n = 0;
    while (t && n + 1 < cap) out[n++] = tmp[--t];
    if (cap) out[n] = 0;
    return n;
}

/* ================================================================== */
/* CPU brand string                                                    */
/* ================================================================== */

/* The part the GUEST is running, named the way a period POST screen names it.
 *
 * ★A brand string is not available and must not be: our CPUID table stops at
 * leaf 0x80000001 because a Pentium Pro / Pentium II has no 0x80000002-4 --
 * asking the HOST for one (what this did) printed the developer's 2020s CPU on
 * a screen describing a 1997 machine, and the two disagree about more than the
 * name: guest sig 0x612/0x634 vs whatever the host is.
 *
 * So the label is derived from the emulated signature, which keeps it correct
 * when the cpu_model knob (or the table) changes without this file changing. */
/* The part's signature: CPUID.1 EAX, or — on a part with no CPUID (486) — the
 * EDX it leaves at RESET#, which is all a BIOS of that age can read. */
static UINT32 guest_signature(void);
UINT32 sysconfig_cpu_signature(void) { return guest_signature(); }

static UINT32 guest_signature(void)
{
    if (!(cpuid_features() & CPUF_CPUID)) return cpuid_reset_edx();
    UINT32 a, b, c, d;
    cpuid_compute(1, 0, &a, &b, &c, &d);
    return a;
}

UINT32 sysconfig_auto_cpu_brand(char *out, UINT32 cap)
{
    if (cap == 0) return 0;
    out[0] = 0;

    UINT32 a = guest_signature();
    UINT32 family = (a >> 8)  & 0x0F;
    UINT32 model  = (a >> 4)  & 0x0F;

    if (family == 6) {
        switch (model) {
        /* Award 4.51PG's own spelling (its CPU table: "Pentium II", seen
         * on the p65up5 board 11-20 — "Pentium II CPU at 300MHz"). */
        case 1:  return str_put(out, cap, "Pentium Pro");
        case 3:
        case 5:
        case 6:  return str_put(out, cap, "Pentium II");
        case 7:
        case 8:  return str_put(out, cap, "Pentium III");
        default: return str_put(out, cap, "Pentium Pro");
        }
    }
    if (family == 15) return str_put(out, cap, "Pentium 4");   /* Award 6.00PG «Intel Pentium 4» — the NetBurst family */
    if (family == 5) return str_put(out, cap, "Pentium");
    if (family == 4) return str_put(out, cap, model == 3 ? "80486DX2" : model == 8 ? "80486DX4" : "80486DX");
    return 0;   /* unknown -> resolve_cpu_type falls back to the vendor */
}

static UINT32 sysconfig_auto_cpu_clock_mhz(char *out, UINT32 cap)
{
    /* The guest part's clock (cpu_clock.h), not the host TSC rate. */
    return fmt_dec_u32(cpu_clock()->mhz, out, cap);
}

/* ================================================================== */
/* Cache sizes                                                         */
/* ================================================================== */

/* Intel CPUID leaf 2 descriptor bytes -> cache sizes in KB.  Only the few a
 * P6-class part reports are decoded; anything else is ignored rather than
 * guessed.  (Our table's EDX 0x06040A42 = 0x42 L2 256K, 0x0A L1d 8K,
 * 0x04 4M-page DTLB, 0x06 L1i 8K.) */
static void guest_leaf2_caches(UINT32 *l1_kb, UINT32 *l2_kb)
{
    UINT32 regs[4];
    *l1_kb = 0; *l2_kb = 0;

    /* ★Ask leaf 0 FIRST.  cpuid_compute() follows the architectural rule for an
     * out-of-range basic leaf and answers with the HIGHEST supported one, so on
     * a profile with max basic = 1 (the default one was, until 2026-11-01) a
     * bare cpuid_compute(2) returns leaf 1.  Decoding those bytes as
     * cache descriptors finds 0x06 and reports a fabricated "8 KB" L1. */
    UINT32 max_basic, b0, c0, d0;
    cpuid_compute(0, 0, &max_basic, &b0, &c0, &d0);
    if (max_basic < 2) return;

    cpuid_compute(2, 0, &regs[0], &regs[1], &regs[2], &regs[3]);
    if ((regs[0] & 0xFF) == 0) return;      /* leaf present but says "no data" */

    for (int r = 0; r < 4; r++) {
        if (regs[r] & 0x80000000u) continue;    /* reserved: bit31 set */
        for (int by = 0; by < 4; by++) {
            /* EAX's low byte is the call count, not a descriptor. */
            if (r == 0 && by == 0) continue;
            UINT8 desc = (UINT8)((regs[r] >> (by * 8)) & 0xFF);
            switch (desc) {
            case 0x06: *l1_kb += 8;   break;   /* L1 code  8K */
            case 0x08: *l1_kb += 16;  break;   /* L1 code 16K */
            case 0x0A: *l1_kb += 8;   break;   /* L1 data  8K */
            case 0x0C: *l1_kb += 16;  break;   /* L1 data 16K */
            case 0x41: *l2_kb  = 128; break;
            case 0x42: *l2_kb  = 256; break;
            case 0x43: *l2_kb  = 512; break;
            case 0x44: *l2_kb  = 1024; break;
            case 0x45: *l2_kb  = 2048; break;
            /* NetBurst (Pentium 4) — SDM Vol. 2A CPUID leaf 2 table: 0x66 L1d 8 KB (4-way · 64 B sectored),
             * 0x79-0x7C L2 128 K / 256 K / 512 K / 1 M (8-way · 64 B sectored).  Our Northwood answers
             * 0x7B — without it the P4 board's POST read «Cache Memory: None» (11-30).  The trace cache
             * (0x70-0x72) holds µops, not bytes, and is not this row. */
            case 0x66: *l1_kb += 8;   break;
            case 0x79: *l2_kb  = 128; break;
            case 0x7A: *l2_kb  = 256; break;
            case 0x7B: *l2_kb  = 512; break;
            case 0x7C: *l2_kb  = 1024; break;
            default: break;
            }
        }
    }
}

/* "Cache Memory" row, in KB — the second-level cache, which is what both
 * Award 4.51 tables mean by it: the P6 part's L2 ("512K" for a Klamath, CPUID
 * leaf 2 descriptor 0x43) on 4.51PG, the board's external cache on 4.51G.
 * The 486 board models no external cache, so it is 0 = "None" there; the
 * on-chip 8 KB L1 is not this row.
 *
 * ★The real 4.51G prints 1024K on our 486 board, and that is NOT a cache it
 * found.  Traced in 0402.001 (11-20): the row shows 16K << CMOS[0x61]
 * (F000:A2BC), and POST's sizing loop (F000:9FEE-A0C2) puts the SiS 471 cache
 * in its test mode, writes 0x5555AAAA at 10000h, then reads 30000h / 50000h /
 * 90000h looking for the pattern to come back through the cache's address
 * aliasing — the first alias distance is the size.  With no cache (ours, and
 * 86Box: neither models the SRAM) nothing ever aliases, every probe misses,
 * and the loop falls through to its last step: a plain write/read-back at
 * 98000h that always matches → code 6 → 1024K, the board's maximum.  A real
 * board with 1 MB of SRAM gives the same answer, which is why the ROM can't
 * tell the two apart. */
UINT32 sysconfig_cache_kb(void)
{
    UINT32 l1_kb, l2_kb;
    guest_leaf2_caches(&l1_kb, &l2_kb);
    return l2_kb;
}

static UINT32 sysconfig_auto_cache(char *out, UINT32 cap)
{
    UINT32 kb = sysconfig_cache_kb();
    if (kb == 0) return str_put(out, cap, "None");
    UINT32 n = fmt_dec_u32(kb, out, cap);
    return n + str_put(out + n, cap - n, "K");
}

/* "EDO DRAM at Row" — the 440FX rows that hold memory, from its DRB map
 * (DRB0-7 = cumulative row ends, i440fx.c), as " 0 1 2 ..." the way Award
 * 4.51PG lists them.  Painted before the guest runs, so this is the power-on
 * map — the same one the period BIOS found (p65up5, 128 MB: rows 0-7).  The
 * DRAM type: Award called our rows EDO on this chipset; the 440FX has no
 * SDRAM.  No host bridge (486 board) = "None". */
static UINT32 sysconfig_auto_edo_rows(char *out, UINT32 cap)
{
    const pci_device_t *hb = pci_find_device(0, 0, 0);
    UINT32 len = 0;
    if (hb && cap) {
        UINT8 prev = 0;
        for (UINT32 i = 0; i < 8; i++) {
            UINT8 drb = hb->config[0x60 + i];
            if (drb > prev && len + 3 <= cap) {
                out[len++] = ' ';
                out[len++] = (char)('0' + i);
            }
            if (drb > prev) prev = drb;
        }
    }
    if (len == 0) return str_put(out, cap, " None");
    out[len] = 0;
    return len;
}

/* ================================================================== */
/* Resolver                                                            */
/* ================================================================== */

/* CPU brand with vendor fallback when CPUID can't expose the brand. */
static UINT32 resolve_cpu_type(char *out, UINT32 cap)
{
    UINT32 n = sysconfig_auto_cpu_brand(out, cap);
    if (n > 0) return n;
    int v = cpu_vendor();
    return str_put(out, cap,
                   v == CPU_VENDOR_AMD   ? "AMD"   :
                   v == CPU_VENDOR_INTEL ? "Intel" :
                                           "Unknown");
}

/* "Serial Port(s)" / "Parallel Port(s)" = the ports the BIOS's presence probe
 * finds, in its probe order (SeaBIOS serial.c: 3F8 2F8 3E8 2E8 · 378 278 —
 * Award prints the same "3F8 2F8" / "378").  Read from the emulated ports, so
 * it follows Setup's Serial/LPT switches and a super I/O's power-on decode.
 * The page is painted before the guest runs, so nothing has moved them yet. */
static UINT32 ports_list(BOOLEAN (*decodes)(UINT16), const UINT16 *probe, int n,
                         char *out, UINT32 cap)
{
    UINT32 len = 0;
    for (int i = 0; i < n; i++) {
        if (!decodes(probe[i])) continue;
        if (len + 5 > cap) break;
        if (len) out[len++] = ' ';
        len += fmt_hex_u32(probe[i], 3, out + len, cap - len);
    }
    if (len == 0) return str_put(out, cap, "None");
    out[len] = 0;
    return len;
}

static UINT32 sysconfig_auto_serial(char *out, UINT32 cap)
{
    static const UINT16 probe[] = { 0x3F8, 0x2F8, 0x3E8, 0x2E8 };
    return ports_list(com_decodes, probe, 4, out, cap);
}

static UINT32 sysconfig_auto_parallel(char *out, UINT32 cap)
{
    static const UINT16 probe[] = { 0x378, 0x278 };
    return ports_list(lpt_decodes, probe, 2, out, cap);
}

/* Map field → configured value pointer in setup_cfg.sysconfig. */
static const char *cfg_value(const setup_cfg_t *c, sysconfig_field_t f)
{
    if (!c) return "auto";
    switch (f) {
    case SYSCFG_CPU_TYPE:        return c->sysconfig.cpu_type;
    case SYSCFG_CPU_CLOCK_MHZ:   return c->sysconfig.cpu_clock_mhz;
    case SYSCFG_CACHE_MEMORY:    return c->sysconfig.cache_memory;
    case SYSCFG_EDO_DRAM_ROWS:   return c->sysconfig.edo_dram_rows;
    case SYSCFG_SERIAL_PORTS:    return c->sysconfig.serial_ports;
    case SYSCFG_PARALLEL_PORTS:  return c->sysconfig.parallel_ports;
    default:                     return "";
    }
}

/* Auto resolution per field.  Fields with no host source return "None". */
static UINT32 resolve_auto(sysconfig_field_t f, char *out, UINT32 cap)
{
    switch (f) {
    case SYSCFG_CPU_TYPE:        return resolve_cpu_type(out, cap);
    case SYSCFG_CPU_CLOCK_MHZ:   return sysconfig_auto_cpu_clock_mhz(out, cap);
    case SYSCFG_CACHE_MEMORY:    return sysconfig_auto_cache(out, cap);
    case SYSCFG_EDO_DRAM_ROWS:   return sysconfig_auto_edo_rows(out, cap);
    case SYSCFG_SERIAL_PORTS:    return sysconfig_auto_serial(out, cap);
    case SYSCFG_PARALLEL_PORTS:  return sysconfig_auto_parallel(out, cap);
    default:
        return str_put(out, cap, "");
    }
}

UINT32 sysconfig_resolve(sysconfig_field_t field, char *out, UINT32 cap)
{
    if (cap == 0) return 0;
    out[0] = 0;

    const char *v = cfg_value(setup_cfg_get(), field);
    if (!v || !v[0] || ini_streq_ci(v, "auto"))
        return resolve_auto(field, out, cap);
    return str_put(out, cap, v);
}
