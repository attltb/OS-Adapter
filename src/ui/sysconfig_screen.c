/*
 * sysconfig_screen.c — R4 System Configurations table painter.
 *
 * Composes the 80x25 cell layout directly into the guest VGA text
 * page buffer (handed to SeaBIOS as fw_cfg "opt/osa/sysconfig") just
 * before vCPU launch.  The buffer survives SeaBIOS POST because of
 * bootsplash.c's NOCLEAR patch, so the table is the first thing the
 * user sees once the guest VGA take-over happens; the OS then boots
 * on top, with each INT 10h teletype write overwriting one cell at a
 * time but inheriting our attribute byte (0x07 = light gray on black).
 *
 * Reference layout: the Award 4.51 table on our two instrument boards, read
 * off their own ROMs (format strings) and screens (11-20):
 *   PCI board  = Award 4.51PG on p65up5 (NDKN0218.AWD) — the PII class's
 *   ISA board  = Award 4.51G  on vli486sv2g (0402.001)  — the 486 class's
 * Both use the same grid; only the rows differ.
 *
 * Grid (80x25):
 *   row  0     blank (Award prints "Award Software, Inc." — not our name)
 *   row  1     "System Configurations" at col 29
 *   row  2     ╔══...══╗  box top (double line)
 *   rows 3-5   upper rows      labels col 2 / 42, ':' col 20 / 60, values col 22 / 62
 *   row  6     ╟──...──╢  divider (single line)
 *   rows 7-12  lower rows
 *   row 13     ╚══...══╝  box bottom
 *   PCI board: rows 14-15 blank, row 16 "PCI device listing.....", row 17 column
 *              header, row 18 ─ rule, rows 19-24 devices (SeaBIOS bootsplash.c)
 *   ISA board: no listing — the boot text starts at row 14 (bootsplash.c)
 *
 * §sysconfig-600pg (2026-12-05) — the P4 class (i845) has the Award 6.00PG table of its
 * instrument board GA-8IRX F9.  Grid = the same as above (86Box atc6310bxii · Award
 * 6.00PG screen, measured 12-05); rows and the listing are 6.00PG's:
 *   rows 3-5   CPU Type · CPU ID/ucode ID · CPU Clock | Base · Extended · Cache Memory (6 digits + K)
 *   rows 7-12  diskettes · disks ("LBA,ATA 66,21476MB") | Display · Serial · Parallel · DDR at Row(s)
 *   row 14+    one "<disk>  HDD S.M.A.R.T. capability .... None" per hard disk
 *   then 2 blank rows, "PCI Devices Listing ...", GA-8IRX's header (with SVID / SSID),
 *   a rule, the devices (bootsplash.c — told where by the page trailer) and an
 *   "ACPI Controller" row.
 * Strings: GA-8IRX F9 `_EN_CODE.BIN` · `awardext.rom` (DESIGN-P4-CLASS §sysconfig-600pg).
 */

#include <stdio.h>
#include <stdlib.h>
#include "sysconfig.h"
#include "vm.h"
#include "guest/disk/topology.h"
#include "guest/vga/vga_state.h"
#include "guest/fw_cfg/fw_cfg.h"
#include "guest/machine.h"   /* bus — which Award table */
#include "guest/disk/ata.h"   /* ata_drive_summary — the IDE rows */
#include "guest/cpu/x86/msr_emu.h"   /* msr_emu_ucode_rev — 6.00PG «CPU ID/ucode ID» */
#include "guest/pci/piix4_acpi.h"    /* PIIX4_SCI_IRQ — 6.00PG «ACPI Controller» row */

/* CP437 box drawing — outer box uses double-line, internal divider is
 * single-line, joined by single-meets-double T characters at the sides
 * (Award Medallion convention).                                       */
#define BOX_HORZ        0xCDu   /* ═ outer top/bottom */
#define BOX_VERT        0xBAu   /* ║ outer sides */
#define BOX_TOP_LEFT    0xC9u   /* ╔ */
#define BOX_TOP_RIGHT   0xBBu   /* ╗ */
#define BOX_BOT_LEFT    0xC8u   /* ╚ */
#define BOX_BOT_RIGHT   0xBCu   /* ╝ */
#define BOX_DIV_HORZ    0xC4u   /* ─ inner divider */
#define BOX_DIV_LEFT    0xC7u   /* ╟ vertical-double + right-single */
#define BOX_DIV_RIGHT   0xB6u   /* ╢ vertical-double + left-single   */

#define ATTR_NORMAL     0x07u   /* light gray on black */

/* ================================================================== */
/* Cell helpers                                                        */
/* ================================================================== */

/* The page is rendered into a BUFFER, not into guest VRAM.
 *
 * It used to be written straight to vs.memory[0x18000] — the flat char/attr
 * layout of the 0xB8000 window.  That coupled this painter to the VRAM layout,
 * and when text moved into the plane-interleaved store the writes kept landing
 * in the old layout while the renderer read the new one: the table silently
 * stopped appearing.  The host has no business knowing that layout.  It renders
 * a plain 80x25 char/attr page here, hands it over as the fw_cfg file
 * "opt/osa/sysconfig", and SeaBIOS puts it on screen with ordinary guest writes
 * — right before the PCI listing it already draws into the same page. */
#define SYSCONFIG_PAGE_BYTES (80u * 25u * 2u)
/* + the listing trailer bootsplash.c reads (absent/old = the 4.51PG listing at row 19):
 *   [0] 0xA6 magic · [1] format (SYSCFG_FMT_*) · [2] first device row · [3] ACPI row's IRQ (0 = none) */
#define SYSCONFIG_TRAILER_BYTES 4u
#define SYSCFG_FMT_451PG  0
#define SYSCFG_FMT_600PG  1
static UINT8 sysconfig_page_buf[SYSCONFIG_PAGE_BYTES + SYSCONFIG_TRAILER_BYTES];

static UINT8 *vram_text(void) { return sysconfig_page_buf; }

const UINT8 *sysconfig_page(UINT32 *len)
{
    if (len) *len = SYSCONFIG_PAGE_BYTES + SYSCONFIG_TRAILER_BYTES;
    return sysconfig_page_buf;
}

static void cell_put(UINT8 *vram, UINT32 row, UINT32 col, UINT8 ch, UINT8 attr)
{
    UINT32 off = (row * 80 + col) * 2;
    vram[off + 0] = ch;
    vram[off + 1] = attr;
}

static UINT32 ascii_len(const char *s)
{
    UINT32 n = 0;
    while (s[n]) n++;
    return n;
}

/* Paint `s` starting at (row, col), padded with spaces to `len` cells. */
static void cell_paint_str(UINT8 *vram, UINT32 row, UINT32 col, UINT32 len,
                           const char *s, UINT8 attr)
{
    UINT32 i = 0;
    while (i < len && s[i]) {
        cell_put(vram, row, col + i, (UINT8)s[i], attr);
        i++;
    }
    while (i < len) {
        cell_put(vram, row, col + i, ' ', attr);
        i++;
    }
}

static void cell_paint_repeat(UINT8 *vram, UINT32 row, UINT32 col,
                              UINT32 len, UINT8 ch, UINT8 attr)
{
    for (UINT32 i = 0; i < len; i++)
        cell_put(vram, row, col + i, ch, attr);
}

/* Fill the entire 80x25 buffer with spaces + ATTR_NORMAL.  Required so
 * subsequent BIOS teletype writes inherit a sane attribute byte rather
 * than the post-VGA-reset 0x00 (black on black, invisible). */
static void cell_fill_clear(UINT8 *vram)
{
    for (UINT32 r = 0; r < 25; r++)
        cell_paint_repeat(vram, r, 0, 80, ' ', ATTR_NORMAL);
}

/* ================================================================== */
/* Number formatting                                                   */
/* ================================================================== */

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

static UINT32 str_append(char *dst, UINT32 cap, UINT32 n, const char *s)
{
    while (s && *s && n + 1 < cap) dst[n++] = *s++;
    if (cap) dst[n] = 0;
    return n;
}

/* ================================================================== */
/* Grid                                                                */
/* ================================================================== */

#define ROW_TITLE     1
#define ROW_BOX_TOP   2
#define ROW_UPPER     3         /* rows 3-5 */
#define ROW_DIVIDER   6
#define ROW_LOWER     7         /* rows 7-12 */
#define ROW_BOX_BOT   13
#define COL_LEFT      2
#define COL_RIGHT     42
#define COLON_OFF     18        /* label col + 18 = ':' (col 20 / 60) */
#define VALUE_OFF     20        /* label col + 20 = value (col 22 / 62) */

/* One "label : value" field.  NULL label = nothing (an empty half). */
static void field(UINT8 *v, UINT32 row, UINT32 col, const char *label, const char *value)
{
    if (!label) return;
    cell_paint_str(v, row, col, ascii_len(label), label, ATTR_NORMAL);
    cell_put(v, row, col + COLON_OFF, ':', ATTR_NORMAL);
    if (value)
        cell_paint_str(v, row, col + VALUE_OFF, ascii_len(value), value, ATTR_NORMAL);
}

/* Right-aligned "<n>K" in `width` digits — Award's memory column. */
static void fmt_kb(UINT32 kb, UINT32 width, char *out, UINT32 cap)
{
    char d[12];
    UINT32 n = fmt_dec_u32(kb, d, sizeof d), o = 0;
    while (n < width && o + 1 < cap) { out[o++] = ' '; width--; }
    for (UINT32 i = 0; i < n && o + 1 < cap; i++) out[o++] = d[i];
    if (o + 1 < cap) out[o++] = 'K';
    out[o] = 0;
}

/* ================================================================== */
/* Drive labels                                                        */
/* ================================================================== */

/* Award's own strings (both ROMs carry the same table). */
static const char *fdd_label(fdd_type_t t)
{
    switch (t) {
    case FDD_TYPE_360K:  return "360K , 5.25 in.";
    case FDD_TYPE_1_2M:  return "1.2M , 5.25 in.";
    case FDD_TYPE_720K:  return "720K , 3.5 in.";
    case FDD_TYPE_1_44M: return "1.44M, 3.5 in.";
    case FDD_TYPE_2_88M: return "2.88M, 3.5 in.";
    case FDD_TYPE_NONE:
    default:             return "None";
    }
}

/* IDE slot, the way Award 4.51PG prints it — from the drive's own IDENTIFY
 * (ata_drive_summary):
 *   hard disk  "LBA ,Mode 4,  536MB"   translation · best PIO mode · size
 *   CD-ROM     "CDROM,Mode 3"
 *   empty      "None"
 * Translation = what OUR BIOS uses for that geometry (SeaBIOS block.c
 * get_translation: CHS within 1024/16/63 → none, C×H ≤ 131072 → large, else
 * LBA), in Award's words "CHS " / "LRG " / "LBA ".  Award itself picked LBA
 * for the 1040/16/63 disk, from its own CMOS rule — the table describes the
 * BIOS that actually runs.  Size = the IDENTIFY CHS capacity in decimal MB,
 * as Award prints it (1040×16×63 → 536MB). */
/*
 * Award 4.51G (486 board) prints less: "User Type ,  536MB" (its auto-detect
 * stores the drive as CMOS type 47 = "User Type"), and it has no ATAPI
 * support at all, so a CD-ROM there reads "None" (its ROM has no CDROM
 * string; the real board showed None with our CD attached, 11-20). */
static void ide_label(ide_position_t pos, BOOLEAN award_451g, char *out, UINT32 cap)
{
    if (cap == 0) return;
    out[0] = 0;
    ata_drive_summary_t d;
    if (!ata_drive_summary((UINT8)(pos >> 1), (UINT8)(pos & 1), &d)
        || (award_451g && d.is_cd)) {
        str_append(out, cap, 0, "None");
        return;
    }
    char mode[2] = { (char)('0' + d.pio_mode), 0 };
    UINT32 n = 0;
    if (d.is_cd) {
        n = str_append(out, cap, n, "CDROM,Mode ");
        str_append(out, cap, n, mode);
        return;
    }
    UINT32 c = d.cylinders, h = d.heads, s = d.spt;
    const char *tr = (c <= 1024 && h <= 16 && s <= 63) ? "CHS "
                   : (c * h <= 131072u)               ? "LRG "
                   :                                     "LBA ";
    UINT32 mb = (UINT32)(((UINT64)c * h * s * 512u) / 1000000u);
    char num[12], pad[8];
    UINT32 nl = fmt_dec_u32(mb, num, sizeof num), p = 0;
    while (nl + p < 5 && p + 1 < sizeof pad) pad[p++] = ' ';
    pad[p] = 0;
    if (award_451g) {
        n = str_append(out, cap, n, "User Type ,");
    } else {
        n = str_append(out, cap, n, tr);
        n = str_append(out, cap, n, ",Mode ");
        n = str_append(out, cap, n, mode);
        n = str_append(out, cap, n, ",");
    }
    n = str_append(out, cap, n, pad);
    n = str_append(out, cap, n, num);
    str_append(out, cap, n, "MB");
}

/* Award 6.00PG's drive cell: "<CHS|LRG|LBA>,<transfer>,<size>MB" · a CD "CDROM,<transfer>"
 * (86Box atc6310bxii screen 12-05: "LBA,ATA 66,21476MB" · "LRG,ATA 66,  258MB" · "CDROM,ATA 66").
 * Size = 5 digits right-aligned · MB (GA-8IRX also carries "GB"/"TB" — past 99999 MB, by
 * the same width, ★estimate).  Transfer: ",ATA <33|66|100>" for an Ultra DMA drive,
 * ",PIO <n>" otherwise — ours offer no Ultra DMA (IDENTIFY word 88), so PIO (★«,PIO n» spelling
 * from the ROM's pieces — not seen on a screen).  Translation: 86Box's 258 MB (500 cyl) drive
 * shows LRG, its 535 MB / 21 GB ones LBA → ≤1024 cylinders = LRG, else LBA. */
static void ide_label_600(ide_position_t pos, char *out, UINT32 cap)
{
    if (cap == 0) return;
    out[0] = 0;
    ata_drive_summary_t d;
    if (!ata_drive_summary((UINT8)(pos >> 1), (UINT8)(pos & 1), &d)) { str_append(out, cap, 0, "None"); return; }
    char mode[2] = { (char)('0' + d.pio_mode), 0 };
    UINT32 n = str_append(out, cap, 0, d.is_cd ? "CDROM" : d.cylinders > 1024 ? "LBA" : "LRG");
    n = str_append(out, cap, n, ",PIO ");
    n = str_append(out, cap, n, mode);
    if (d.is_cd) return;
    UINT64 mb = ((UINT64)d.total_sectors * 512u) / 1000000u;
    const char *unit = "MB";
    if (mb > 99999) { mb /= 1000; unit = "GB"; }
    char num[12];
    UINT32 nl = fmt_dec_u32((UINT32)mb, num, sizeof num);
    n = str_append(out, cap, n, ",");
    for (; nl < 5; nl++) n = str_append(out, cap, n, " ");
    n = str_append(out, cap, n, num);
    str_append(out, cap, n, unit);
}

/* The GA-8IRX table (§sysconfig-600pg).  Returns the first PCI device row. */
static UINT32 paint_600pg(UINT8 *v)
{
    char cpu_type[49], cpu_line[64], cpu_clock[24], idbuf[24];
    sysconfig_resolve(SYSCFG_CPU_TYPE,      cpu_type,  sizeof(cpu_type));
    sysconfig_resolve(SYSCFG_CPU_CLOCK_MHZ, cpu_clock, sizeof(cpu_clock));
    /* «Intel Pentium II» on 86Box's 6.00PG — the vendor leads */
    UINT32 n = 0;
    cpu_line[0] = 0;
    if (cpu_type[0] && cpu_type[0] != 'I' && cpu_type[0] != 'A') n = str_append(cpu_line, sizeof cpu_line, 0, "Intel ");
    str_append(cpu_line, sizeof cpu_line, n, cpu_type);
    n = str_append(cpu_clock, sizeof cpu_clock, ascii_len(cpu_clock), "MHz");
    /* «0651/FF»: CPUID.1 EAX low word · the loaded microcode update's revision (2 hex digits;
     * none loaded = 00 — SeaBIOS loads none, the real board would show 0B for 0F24) */
    {
        UINT32 sig = sysconfig_cpu_signature(), rev = msr_emu_ucode_rev();
        static const char hx[] = "0123456789ABCDEF";
        UINT32 k = 0;
        for (int sh = 12; sh >= 0; sh -= 4) idbuf[k++] = hx[(sig >> sh) & 0xF];
        idbuf[k++] = '/';
        idbuf[k++] = hx[(rev >> 4) & 0xF];
        idbuf[k++] = hx[rev & 0xF];
        idbuf[k] = 0;
    }
    char base_mem[16], ext_mem[16], cache_kb[16], cache[24];
    fmt_kb(640, 6, base_mem, sizeof base_mem);
    fmt_kb(g_guest_ram_mb * 1024U - 1024U, 6, ext_mem, sizeof ext_mem);
    UINT32 ckb = sysconfig_cache_kb();
    sysconfig_resolve(SYSCFG_CACHE_MEMORY, cache, sizeof cache);
    if (ckb && cache[0] >= '0' && cache[0] <= '9') fmt_kb(ckb, 6, cache_kb, sizeof cache_kb);
    else str_append(cache_kb, sizeof cache_kb, 0, cache);
    field(v, 3, COL_LEFT,  "CPU Type",        cpu_line);
    field(v, 3, COL_RIGHT, "Base Memory",     base_mem);
    field(v, 4, COL_LEFT,  "CPU ID/ucode ID", idbuf);
    field(v, 4, COL_RIGHT, "Extended Memory", ext_mem);
    field(v, 5, COL_LEFT,  "CPU Clock",       cpu_clock);
    field(v, 5, COL_RIGHT, "Cache Memory",    cache_kb);

    static const struct { ide_position_t pos; const char *label; } disks[4] = {
        { IDE_PRIMARY_MASTER,   "Pri. Master Disk" }, { IDE_PRIMARY_SLAVE,   "Pri. Slave  Disk" },
        { IDE_SECONDARY_MASTER, "Sec. Master Disk" }, { IDE_SECONDARY_SLAVE, "Sec. Slave  Disk" },
    };
    const topology_t *topo = topology_get();
    field(v, 7, COL_LEFT, "Diskette Drive A", topo ? fdd_label(topo->fdd[0].type) : "None");
    field(v, 8, COL_LEFT, "Diskette Drive B", topo ? fdd_label(topo->fdd[1].type) : "None");
    for (UINT32 i = 0; i < 4; i++) {
        char lab[32];
        ide_label_600(disks[i].pos, lab, sizeof lab);
        field(v, 9 + i, COL_LEFT, disks[i].label, lab);
    }
    char ser_ports[24], par_ports[24], rows[24];
    sysconfig_resolve(SYSCFG_SERIAL_PORTS,   ser_ports, sizeof(ser_ports));
    sysconfig_resolve(SYSCFG_PARALLEL_PORTS, par_ports, sizeof(par_ports));
    sysconfig_resolve(SYSCFG_EDO_DRAM_ROWS,  rows,      sizeof(rows));   /* DRB walk — " 0 1" · " None" */
    field(v, 7,  COL_RIGHT, "Display Type",     "EGA/VGA");
    field(v, 8,  COL_RIGHT, "Serial Port(s)",   ser_ports);
    field(v, 9,  COL_RIGHT, "Parallel Port(s)", par_ports);
    field(v, 10, COL_RIGHT, "DDR at Row(s)",    rows[0] == ' ' ? rows + 1 : rows);

    /* Below the box: one S.M.A.R.T. line per hard disk (ours report no S.M.A.R.T. → None) */
    UINT32 row = ROW_BOX_BOT + 1;
    for (UINT32 i = 0; i < 4; i++) {
        ata_drive_summary_t d;
        if (!ata_drive_summary((UINT8)(disks[i].pos >> 1), (UINT8)(disks[i].pos & 1), &d) || d.is_cd) continue;
        char line[80];
        UINT32 k = str_append(line, sizeof line, 0, disks[i].label);
        str_append(line, sizeof line, k, "  HDD S.M.A.R.T. capability .... None");
        cell_paint_str(v, row++, 0, ascii_len(line), line, ATTR_NORMAL);
    }
    row += 2;
    cell_paint_str(v, row, 0, ascii_len("PCI Devices Listing ..."), "PCI Devices Listing ...", ATTR_NORMAL);
    const char *hdr = "Bus  Dev  Fun  Vendor Device  SVID  SSID Class  Device Class               IRQ";
    cell_paint_str(v, row + 1, 0, ascii_len(hdr), hdr, ATTR_NORMAL);
    cell_paint_repeat(v, row + 2, 0, 80, BOX_DIV_HORZ, ATTR_NORMAL);
    return row + 3;
}

/* ================================================================== */
/* Public — paint                                                      */
/* ================================================================== */

static void sysconfig_dump(void);
static void sysconfig_paint_inner(void);
void sysconfig_paint_screen(void)
{
    sysconfig_paint_inner();
    sysconfig_dump();
}

static void sysconfig_paint_inner(void)
{
    UINT8 *v = vram_text();
    const BOOLEAN isa = machine_get()->bus != MACHINE_BUS_PCI;

    /* Clear to spaces with our attribute, so later guest teletype writes
     * don't land with attr=0 (invisible). */
    cell_fill_clear(v);

    {
        const char *title = "System Configurations";
        cell_paint_str(v, ROW_TITLE, 29, ascii_len(title), title, ATTR_NORMAL);
    }

    /* Box: outer double line, divider single line with ╟/╢ T-pieces. */
    cell_put(v, ROW_BOX_TOP, 0, BOX_TOP_LEFT, ATTR_NORMAL);
    cell_paint_repeat(v, ROW_BOX_TOP, 1, 78, BOX_HORZ, ATTR_NORMAL);
    cell_put(v, ROW_BOX_TOP, 79, BOX_TOP_RIGHT, ATTR_NORMAL);
    cell_put(v, ROW_DIVIDER, 0, BOX_DIV_LEFT, ATTR_NORMAL);
    cell_paint_repeat(v, ROW_DIVIDER, 1, 78, BOX_DIV_HORZ, ATTR_NORMAL);
    cell_put(v, ROW_DIVIDER, 79, BOX_DIV_RIGHT, ATTR_NORMAL);
    cell_put(v, ROW_BOX_BOT, 0, BOX_BOT_LEFT, ATTR_NORMAL);
    cell_paint_repeat(v, ROW_BOX_BOT, 1, 78, BOX_HORZ, ATTR_NORMAL);
    cell_put(v, ROW_BOX_BOT, 79, BOX_BOT_RIGHT, ATTR_NORMAL);
    for (UINT32 r = ROW_UPPER; r < ROW_BOX_BOT; r++) {
        if (r == ROW_DIVIDER) continue;
        cell_put(v, r, 0, BOX_VERT, ATTR_NORMAL);
        cell_put(v, r, 79, BOX_VERT, ATTR_NORMAL);
    }

    UINT8 *trailer = v + SYSCONFIG_PAGE_BYTES;
    if (machine_get()->chipset == MACHINE_CHIPSET_I845_ICH2) {      /* §sysconfig-600pg */
        UINT32 first = paint_600pg(v);
        trailer[0] = 0xA6; trailer[1] = SYSCFG_FMT_600PG; trailer[2] = (UINT8)first; trailer[3] = PIIX4_SCI_IRQ;
        fw_cfg_sysconfig_publish(SYSCONFIG_PAGE_BYTES + SYSCONFIG_TRAILER_BYTES);
        return;
    }
    trailer[0] = 0xA6; trailer[1] = SYSCFG_FMT_451PG; trailer[2] = 19; trailer[3] = 0;

    char cpu_type[49], cpu_clock[24], cache[24];
    char ser_ports[24], par_ports[24], edo_rows[24];
    sysconfig_resolve(SYSCFG_CPU_TYPE,       cpu_type,  sizeof(cpu_type));
    sysconfig_resolve(SYSCFG_CPU_CLOCK_MHZ,  cpu_clock, sizeof(cpu_clock));
    sysconfig_resolve(SYSCFG_CACHE_MEMORY,   cache,     sizeof(cache));
    sysconfig_resolve(SYSCFG_SERIAL_PORTS,   ser_ports, sizeof(ser_ports));
    sysconfig_resolve(SYSCFG_PARALLEL_PORTS, par_ports, sizeof(par_ports));
    sysconfig_resolve(SYSCFG_EDO_DRAM_ROWS,  edo_rows,  sizeof(edo_rows));

    /* Memory (no knob): 4.51PG right-aligns 7 digits, 4.51G 5. */
    char base_mem[16], ext_mem[16];
    const UINT32 mw = isa ? 5 : 7;
    fmt_kb(640, mw, base_mem, sizeof base_mem);
    fmt_kb(g_guest_ram_mb * 1024U - 1024U, mw, ext_mem, sizeof ext_mem);

    /* Every part we model has its FPU on chip (486DX onward). */
    if (isa) {
        /* Award 4.51G (0402.001). */
        char clock_mhz[24];
        UINT32 n = str_append(clock_mhz, sizeof clock_mhz, 0, cpu_clock);
        str_append(clock_mhz, sizeof clock_mhz, n, "MHz");
        /* Cache Memory: right-aligned like the memory column when it is a
         * size, else as resolved ("None" — sysconfig_cache_kb). */
        char cache_kb[16];
        UINT32 ckb = sysconfig_cache_kb();
        if (ckb && cache[0] >= '0' && cache[0] <= '9') fmt_kb(ckb, 5, cache_kb, sizeof cache_kb);
        else str_append(cache_kb, sizeof cache_kb, 0, cache);
        field(v, 3, COL_LEFT,  "CPU Type",        cpu_type);
        field(v, 3, COL_RIGHT, "Base Memory",     base_mem);
        field(v, 4, COL_LEFT,  "Co-Processor",    "Installed");
        field(v, 4, COL_RIGHT, "Extended Memory", ext_mem);
        field(v, 5, COL_LEFT,  "CPU Clock",       clock_mhz);
        field(v, 5, COL_RIGHT, "Cache Memory",    cache_kb);
    } else {
        /* Award 4.51PG (NDKN0218.AWD): "<brand> CPU at <n>MHz" on one row. */
        char cpu_line[64];
        UINT32 n = str_append(cpu_line, sizeof cpu_line, 0, cpu_type);
        n = str_append(cpu_line, sizeof cpu_line, n, " CPU at ");
        n = str_append(cpu_line, sizeof cpu_line, n, cpu_clock);
        str_append(cpu_line, sizeof cpu_line, n, "MHz");
        field(v, 3, COL_LEFT,  "CPU",             cpu_line);
        field(v, 4, COL_LEFT,  "Co-Processor",    "Installed");
        field(v, 4, COL_RIGHT, "Base Memory",     base_mem);
        field(v, 5, COL_LEFT,  "Cache Memory",    cache);
        field(v, 5, COL_RIGHT, "Extended Memory", ext_mem);
    }

    char ide_pm[24], ide_ps[24], ide_sm[24], ide_ss[24];
    ide_label(IDE_PRIMARY_MASTER, isa,   ide_pm, sizeof(ide_pm));
    ide_label(IDE_PRIMARY_SLAVE, isa,    ide_ps, sizeof(ide_ps));
    ide_label(IDE_SECONDARY_MASTER, isa, ide_sm, sizeof(ide_sm));
    ide_label(IDE_SECONDARY_SLAVE, isa,  ide_ss, sizeof(ide_ss));
    const topology_t *topo = topology_get();
    field(v, 7,  COL_LEFT, "Diskette Drive  A", topo ? fdd_label(topo->fdd[0].type) : "None");
    field(v, 8,  COL_LEFT, "Diskette Drive  B", topo ? fdd_label(topo->fdd[1].type) : "None");
    field(v, 9,  COL_LEFT, "Pri. Master  Disk", ide_pm);
    field(v, 10, COL_LEFT, "Pri. Slave   Disk", ide_ps);
    field(v, 11, COL_LEFT, "Sec. Master  Disk", ide_sm);
    field(v, 12, COL_LEFT, "Sec. Slave   Disk", ide_ss);

    field(v, 7, COL_RIGHT, "Display Type",     "EGA/VGA");
    field(v, 8, COL_RIGHT, "Serial Port(s)",   ser_ports);
    field(v, 9, COL_RIGHT, "Parallel Port(s)", par_ports);
    if (!isa) {
        /* The row list is " 0 1 ..." / " None" — Award's strings carry the
         * leading space, so it starts one past the usual value column. */
        field(v, 10, COL_RIGHT, "EDO DRAM at Row",  NULL);
        cell_paint_str(v, 10, COL_RIGHT + VALUE_OFF - 1, ascii_len(edo_rows), edo_rows, ATTR_NORMAL);
        field(v, 11, COL_RIGHT, "BEDO DRAM at Row", NULL);
        cell_paint_str(v, 11, COL_RIGHT + VALUE_OFF - 1, 5, " None", ATTR_NORMAL);

        /* PCI listing scaffold.  The device rows (19-24) are SeaBIOS's
         * (bootsplash.c os_adapter_display_pci_listing): the IRQ column needs
         * the interrupt lines its PCI init assigns, long after this paint.
         * Columns: keep in sync with it. */
        cell_paint_str(v, 16, 0, ascii_len("PCI device listing....."),
                       "PCI device listing.....", ATTR_NORMAL);
        const char *hdr =
            "Bus No. Device No. Func No. Vendor ID   Device ID   Device Class           IRQ";
        cell_paint_str(v, 17, 0, ascii_len(hdr), hdr, ATTR_NORMAL);
        cell_paint_repeat(v, 18, 0, 80, BOX_DIV_HORZ, ATTR_NORMAL);
    }

    /* The page exists now — let fw_cfg hand it to SeaBIOS. */
    fw_cfg_sysconfig_publish(SYSCONFIG_PAGE_BYTES + SYSCONFIG_TRAILER_BYTES);
}

/* OSA_SYSCFG_DUMP=<file> — the rendered page + trailer, as handed over (the guest's own
 * boot text scrolls the top of the table away within a second). */
static void sysconfig_dump(void)
{
    const char *f = getenv("OSA_SYSCFG_DUMP");
    if (!f || !*f) return;
    FILE *fp = fopen(f, "wb");
    if (!fp) return;
    fwrite(sysconfig_page_buf, 1, sizeof sysconfig_page_buf, fp);
    fclose(fp);
}
