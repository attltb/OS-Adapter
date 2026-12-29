/*
 * tools/tests/device/v3vdump.c
 *
 * 3dfx Voodoo3 2000 VBIOS register-programming extractor — the fact-gathering
 * pass for the open Voodoo3 VBIOS (vgasrc banshee backend · DESIGN-P4-CLASS V8.2).
 * Same shape as s3vdump.c: run under the REAL card ROM (2k11sd · `video_bios =
 * real`) and dump, per video mode, the whole register file the ROM programmed:
 *
 *   MISC (3CC) / SR 00-07 / CR 00-3F (CR1A-1E = Banshee extension) / GR 00-08 /
 *   AR 00-14 / the I/O BAR's dwords (init · PLL · DAC mode · video processor) —
 *   all but status (00, volatile), dacAddr/dacData (50/54) and the VGA alias (B0-DF).
 *
 * Passes: 4F00 + 4F01 + 4F02 for every listed mode · unlisted VBE numbers
 * 100-2FF (4F01 answers) · native INT10 AH=00 numbers 14-7F that change the
 * register file · legacy 03/12/13 · VBE probes (0A 0B 10 15) · int10 services ·
 * 4F10 power states.
 *
 * Register VALUES are facts about the hardware programming model — the output
 * feeds our own mode tables; no VBIOS code is copied.
 *
 *   make build/fixtures/installed-v3vdump.img
 *   tools/prun.sh once experiments/ini/video/v3vdump.ini 120     ; the 0xE9 log
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[V3VD] "

extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];

extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = \
    "mov ax, 4F02h" "int 10h" parm [bx] value [ax] modify [];

static unsigned char g_vib[512];
extern unsigned int vbe_ctrl_info(void __near *buf);
#pragma aux vbe_ctrl_info = \
    "push es" "mov ax, ds" "mov es, ax" "mov ax, 4F00h" "int 10h" "pop es" \
    parm [di] value [ax] modify [];

static unsigned char g_mib[256];
extern unsigned int vbe_mode_info(unsigned int mode, void __near *buf);
#pragma aux vbe_mode_info = \
    "push es" "mov ax, ds" "mov es, ax" "mov ax, 4F01h" "int 10h" "pop es" \
    parm [cx] [di] value [ax] modify [];

/* ---- 32-bit I/O (PCI mechanism #1 · the card's I/O BAR) ---- */
unsigned long g_v32;
extern void pd_out(unsigned int port);
#pragma aux pd_out = "mov eax, g_v32" "out dx, eax" parm [dx] modify [ax];
extern void pd_in(unsigned int port);
#pragma aux pd_in = "in eax, dx" "mov g_v32, eax" parm [dx] modify [ax];

static unsigned long pci_addr;
static unsigned int  g_io;                 /* I/O BAR (BAR2) base, 0 = not found */
static unsigned long pci_r32(unsigned int off)
{
    g_v32 = pci_addr | (off & 0xFCu); pd_out(0xCF8);
    pd_in(0xCFC); return g_v32;
}
static int find_card(void)
{
    unsigned int bus, dev;
    for (bus = 0; bus < 4u; bus++)
        for (dev = 0; dev < 32u; dev++) {
            pci_addr = 0x80000000UL | ((unsigned long)bus << 16) | ((unsigned long)dev << 11);
            if (pci_r32(0) == 0x0005121AUL) {
                g_io = (unsigned int)(pci_r32(0x18) & 0xFFFCUL);
                return 1;
            }
        }
    return 0;
}
static unsigned long io_r32(unsigned int off) { pd_in(g_io + off); return g_v32; }

/* ---- VGA register access ---- */
/* A monochrome mode (MISC b0 = 0) moves the CRTC to 3B4h and Input Status #1 (the
 * attribute flip-flop reset) to 3BAh — reading 3D4h/3DAh there gives nothing defined. */
static unsigned int mono_off(void) { return (in_byte(0x3CC) & 1) ? 0 : 0x20; }
static unsigned char crtc_r(unsigned char idx)
{
    unsigned int b = 0x3D4 - mono_off();
    out_byte(b, idx);
    return in_byte(b + 1);
}
static unsigned char seq_r(unsigned char idx)  { out_byte(0x3C4, idx); return in_byte(0x3C5); }
static unsigned char gr_r(unsigned char idx)   { out_byte(0x3CE, idx); return in_byte(0x3CF); }
static unsigned char ar_r(unsigned char idx)
{
    unsigned char v;
    unsigned int st = 0x3DA - mono_off();
    in_byte(st);
    out_byte(0x3C0, idx);
    v = in_byte(0x3C1);
    in_byte(st);
    out_byte(0x3C0, 0x20);
    return v;
}

static void say(const char *s) { log_str(s); }

static void hex_row(const char *name, unsigned char base,
                    unsigned char count, unsigned char (*rd)(unsigned char))
{
    unsigned char i;
    for (i = 0; i < count; i++) {
        if ((i & 15) == 0) {
            if (i) log_nl();
            say(TAG); say(name); log_hex8((unsigned char)(base + i));
            say(":");
        }
        log_char(' ');
        log_hex8(rd((unsigned char)(base + i)));
    }
    log_nl();
}

static void dump_io(void)
{
    unsigned int off, n = 0;
    if (!g_io) return;
    for (off = 0x04; off < 0x100u; off += 4) {
        if (off == 0x50 || off == 0x54 || (off >= 0xB0 && off < 0xE0)) continue;
        if ((n & 7) == 0) { if (n) log_nl(); say(TAG); say("IO "); log_hex8((unsigned char)off); say(":"); }
        log_char(' ');
        log_hex32(io_r32(off));
        n++;
    }
    log_nl();
}

static void dump_regs(void)
{
    say(TAG); say("MISC="); log_hex8(in_byte(0x3CC)); log_nl();
    hex_row("SR ", 0x00, 0x08, seq_r);
    hex_row("CR ", 0x00, 0x40, crtc_r);
    hex_row("GR ", 0x00, 0x09, gr_r);
    hex_row("AR ", 0x00, 0x15, ar_r);
    dump_io();
}

static void mib_line(unsigned int m, unsigned int rc)
{
    say(TAG); say("mib mode="); log_hex16(m); say(" rc="); log_hex16(rc);
    if (rc == 0x004Fu) {
        say(" attr="); log_hex16((unsigned int)g_mib[0] | ((unsigned int)g_mib[1] << 8));
        say(" pitch="); log_hex16((unsigned int)g_mib[0x10] | ((unsigned int)g_mib[0x11] << 8));
        say(" res="); log_hex16((unsigned int)g_mib[0x12] | ((unsigned int)g_mib[0x13] << 8));
        say("x"); log_hex16((unsigned int)g_mib[0x14] | ((unsigned int)g_mib[0x15] << 8));
        say(" bpp="); log_hex8(g_mib[0x19]);
        say(" mm="); log_hex8(g_mib[0x1B]);
    }
    log_nl();
}

/* AX=4F<fn>h BL/CX/DX as given, ES:DI=buf — «does the ROM answer this VBE
 * function, and with what» (AX back, BX into *bxo).  Probed: the functions past
 * VBE 1.2 (09 palette · 0A PM interface · 0B), the separate specs (10 VBE/PM ·
 * 15 VBE/DDC, incl. reading EDID block 0), and one number no spec defines (20)
 * — the ROM's own «not supported» answer.  §rom-size: the open VBIOS keeps only
 * what the card ROM answers, and answers it the same way. */
extern unsigned int vbe_probe(unsigned int ax, unsigned int bx, unsigned int cx,
                              unsigned int dx, void __near *buf,
                              unsigned int __near *bxo);
#pragma aux vbe_probe = \
    "push es"               \
    "push ds"               \
    "pop es"                \
    "push si"               \
    "int 10h"               \
    "pop si"                \
    "mov [si], bx"          \
    "pop es"                \
    parm [ax] [bx] [cx] [dx] [di] [si] value [ax] modify [bx cx dx];

static unsigned char g_pbuf[256];
static unsigned int g_pbx;

static void probe(const char *name, unsigned int ax, unsigned int bx,
                  unsigned int cx, unsigned int dx)
{
    unsigned int i, rc;
    for (i = 0; i < 8; i++) g_pbuf[i] = 0xEE;
    g_pbx = 0xEEEE;
    rc = vbe_probe(ax, bx, cx, dx, g_pbuf, &g_pbx);
    say(TAG); say("probe "); say(name); say(" ax="); log_hex16(rc);
    say(" bx="); log_hex16(g_pbx); say(" buf=");
    for (i = 0; i < 8; i++) log_hex8(g_pbuf[i]);
    log_nl();
}

/* 4F0Bh BL=00 «nearest pixel clock»: ECX in → ECX out. */
extern unsigned int vbe_pixclock(void);
#pragma aux vbe_pixclock = \
    "mov ecx, g_v32" "mov ax, 4F0Bh" "xor bx, bx" "xor dx, dx" "int 10h" "mov g_v32, ecx" \
    value [ax] modify [bx cx dx];

/* 4F0Ah: ES:DI · CX of the protected-mode table. */
static unsigned int g_pm_es, g_pm_di, g_pm_cx;
extern unsigned int vbe_pmi(void);
#pragma aux vbe_pmi = \
    "push es" "xor di, di" "mov es, di" "xor bx, bx" "mov ax, 4F0Ah" "int 10h" \
    "mov g_pm_es, es" "mov g_pm_di, di" "mov g_pm_cx, cx" "pop es" \
    value [ax] modify [bx cx dx di];

/* ---- §pmi-exec (V8.5): the 4F0Ah routines run as a VBE 2.0 client runs them —
 * copied into a 32-bit code segment and near-called from protected mode
 * (v3vpm.S, the harness).  What each one left in the card is printed. */
#include "v3vpm.inc"

#pragma pack(1)
static struct {
    unsigned int  gdt_lim;
    unsigned long gdt_base;
    unsigned int  stub_off, stub_sel;
    unsigned long ebx, ecx, edx, edi;
    unsigned int  rseg, rsp;
} g_pb;
#pragma pack()
static unsigned char g_pmgdt[32];
static unsigned char g_pmbuf[512];
static unsigned char g_pal[16];

extern void pm_call(void __near *blk, void __near *code);
#pragma aux pm_call = "call di" parm [si] [di] modify [];

extern unsigned int msw(void);
#pragma aux msw = "smsw ax" value [ax];

static void gdt_desc(unsigned int sel, unsigned long base, unsigned char acc, unsigned char fl)
{
    unsigned char *d = g_pmgdt + sel;
    d[0] = 0xFF; d[1] = 0xFF;
    d[2] = (unsigned char)base; d[3] = (unsigned char)(base >> 8); d[4] = (unsigned char)(base >> 16);
    d[5] = acc; d[6] = fl; d[7] = (unsigned char)(base >> 24);
}

/* Run routine <fn> (the table's word 0/1/2) with EBX ECX EDX EDI. */
static void pm_run(unsigned int cx, unsigned int fn, unsigned long ebx, unsigned long ecx,
                   unsigned long edx, unsigned long edi)
{
    unsigned int target = ((unsigned int *)g_pmbuf)[fn];
    long rel = (long)target - (long)(cx + 5u);
    g_pmbuf[cx] = 0xE8;                         /* call rel32 */
    g_pmbuf[cx + 1] = (unsigned char)rel; g_pmbuf[cx + 2] = (unsigned char)(rel >> 8);
    g_pmbuf[cx + 3] = (unsigned char)(rel >> 16); g_pmbuf[cx + 4] = (unsigned char)(rel >> 24);
    g_pmbuf[cx + 5] = 0x66; g_pmbuf[cx + 6] = 0xCB;   /* o16 retf */
    g_pb.stub_off = cx; g_pb.stub_sel = 0x18;
    g_pb.ebx = ebx; g_pb.ecx = ecx; g_pb.edx = edx; g_pb.edi = edi;
    pm_call(&g_pb, v3vpm);
}

static void dac_line(unsigned char first, unsigned int n)
{
    unsigned int i;
    say(TAG); say("  dac "); log_hex8(first); say(":");
    out_byte(0x3C7, first);
    for (i = 0; i < n * 3u; i++) { say(" "); log_hex8(in_byte(0x3C9)); }
    log_nl();
}

static void pmi_exec(unsigned char __far *t, unsigned int cx)
{
    unsigned long lin = (unsigned long)read_ds() << 4;
    unsigned int i;
    if (msw() & 1u) {       /* V86 (JEMMEX · EMM386): CR0 is the monitor's — real mode only */
        say(TAG); say("4F0A exec: skip (V86 — run the -rm fixture)"); log_nl();
        return;
    }
    if (cx > sizeof g_pmbuf - 8u) { say(TAG); say("4F0A exec: table too big"); log_nl(); return; }
    for (i = 0; i < cx; i++) g_pmbuf[i] = t[i];
    for (i = 0; i < 8u; i++) g_pmgdt[i] = 0;
    gdt_desc(0x08, lin, 0x9A, 0x00);                    /* code16 = the .COM */
    gdt_desc(0x10, lin, 0x92, 0x00);                    /* data16 = the .COM */
    gdt_desc(0x18, lin + (unsigned)g_pmbuf, 0x9A, 0x40); /* code32 = the table copy */
    g_pb.gdt_lim = 31; g_pb.gdt_base = lin + (unsigned)g_pmgdt; g_pb.rseg = read_ds();

    vbe_set_mode(0x101);
    say(TAG); say("4F0A exec (mode 101)"); log_nl();
    /* SetWindow: DX = position (64 KB units) */
    pm_run(cx, 0, 0, 0, 0x0003ul, 0);
    say(TAG); say("  window 3: vgaInit1="); log_hex32(io_r32(0x2C)); log_nl();
    pm_run(cx, 0, 0, 0, 0x0102ul, 0);
    say(TAG); say("  window 102: vgaInit1="); log_hex32(io_r32(0x2C)); log_nl();
    pm_run(cx, 0, 0, 0, 0x0000ul, 0);
    say(TAG); say("  window 0: vgaInit1="); log_hex32(io_r32(0x2C)); log_nl();
    /* SetDisplayStart: BL b7 = wait · CX:DX = start / 4 */
    pm_run(cx, 1, 0x00ul, 0x1234ul, 0x0005ul, 0);
    say(TAG); say("  start 5:1234: deskStart="); log_hex32(io_r32(0xE4)); log_nl();
    pm_run(cx, 1, 0x80ul, 0x0010ul, 0x0000ul, 0);
    say(TAG); say("  start 0:0010 wait: deskStart="); log_hex32(io_r32(0xE4)); log_nl();
    pm_run(cx, 1, 0x00ul, 0x0000ul, 0x0000ul, 0);
    /* SetPalette: BL · CX entries from DX · ES:EDI B,G,R,x */
    g_pal[0] = 0x01; g_pal[1] = 0x02; g_pal[2] = 0x03; g_pal[3] = 0x00;
    g_pal[4] = 0x3F; g_pal[5] = 0x20; g_pal[6] = 0x10; g_pal[7] = 0x00;
    g_pal[8] = 0x11; g_pal[9] = 0x22; g_pal[10] = 0x33; g_pal[11] = 0x2A;
    pm_run(cx, 2, 0x00ul, 3ul, 0x20ul, (unsigned)g_pal);
    say(TAG); say("  palette 3 @20:"); log_nl();
    dac_line(0x1F, 5);
    pm_run(cx, 2, 0x80ul, 1ul, 0x40ul, (unsigned)g_pal + 8u);
    say(TAG); say("  palette 1 @40 wait:"); log_nl();
    dac_line(0x40, 1);
    /* Not probed: CX = 0 — the ROM's `loop` runs 2^32 times off the end of ES and the
     * machine resets (V8.5: the dump restarted from «begin» each time). */
    int10_set_mode(0x03);
}

/* §pmi: what a caller of 4F0Ah sees — the three code offsets inside the table and
 * the port / memory lists (the code itself is the implementation's own: «layout»
 * lines carry its size and offsets, which v3vdump-diff does not compare). */
static void pmi_tests(void)
{
    static const unsigned long clk[] = { 1000000ul, 25175000ul, 28322000ul, 31500000ul,
        40000000ul, 65000000ul, 108000000ul, 135000000ul, 157500000ul, 200000000ul,
        300000000ul, 0ul };
    unsigned int i, rc;
    unsigned char __far *t;
    unsigned int __far *w;
    for (i = 0; clk[i]; i++) {
        g_v32 = clk[i];
        rc = vbe_pixclock();
        say(TAG); say("4F0B "); log_hex16((unsigned int)(clk[i] >> 16)); log_hex16((unsigned int)clk[i]);
        say(" ax="); log_hex16(rc); say(" ecx="); log_hex16((unsigned int)(g_v32 >> 16));
        log_hex16((unsigned int)g_v32); log_nl();
    }
    rc = vbe_pmi();
    say(TAG); say("4F0A ax="); log_hex16(rc); log_nl();
    if (rc != 0x004Fu)
        return;
    t = (unsigned char __far *)(((unsigned long)g_pm_es << 16) | g_pm_di);
    w = (unsigned int __far *)t;
    say(TAG); say("4F0A layout es:di="); log_hex16(g_pm_es); say(":"); log_hex16(g_pm_di);
    say(" cx="); log_hex16(g_pm_cx); say(" ofs="); log_hex16(w[0]); say(" "); log_hex16(w[1]);
    say(" "); log_hex16(w[2]); say(" "); log_hex16(w[3]); log_nl();
    say(TAG); say("4F0A offsets inside the table: ");
    for (i = 0; i < 4u; i++) say(w[i] >= 8u && w[i] < g_pm_cx ? "y" : "n");
    log_nl();
    w = (unsigned int __far *)(t + w[3]);
    say(TAG); say("4F0A ports:");
    for (i = 0; i < 16u; i++) { say(" "); log_hex16(w[i]); if (w[i] == 0xFFFFu) break; }
    say(" mem:");
    for (i++; i < 24u; i++) { say(" "); log_hex16(w[i]); if (w[i] == 0xFFFFu) break; }
    log_nl();
    pmi_exec(t, g_pm_cx);
}

/* ---- §crtcinfo: 4F02h with D11 — the VBE 3.0 CRTCInfoBlock at ES:DI (refresh-rate
 * control).  The register file after each set is what the ROM made of the block.
 * The ROM hangs on a doubled mode whose display end is below 512 (C000:3B6C waits
 * on CR07 b6 forever), so such a mode is probed without D11 first and skipped. */
struct crtc_info {
    unsigned int ht, hss, hse, vt, vss, vse;
    unsigned char flags;
    unsigned long clk;
    unsigned int refresh;
    unsigned char pad[40];
};
static struct crtc_info g_ci;
extern unsigned int vbe_set_crtc(unsigned int mode, void __near *ci);
#pragma aux vbe_set_crtc = \
    "push es" "push ds" "pop es" "mov ax, 4F02h" "int 10h" "pop es" \
    parm [bx] [di] value [ax] modify [];

static void crtc_pass(void)
{
    static const struct { unsigned int mode, ht, hss, hse, vt, vss, vse; unsigned char fl;
                          unsigned long clk; } t[] = {
        { 0x101,  832,  696,  752,  509,  481,  484, 0x0c,  36000000ul },
        { 0x103, 1056,  816,  896,  625,  601,  604, 0x00,  49500000ul },
        { 0x105, 1312, 1040, 1136,  800,  769,  772, 0x00,  78750000ul },
        { 0x105, 1344, 1048, 1184,  806,  771,  777, 0x0c,  65000000ul },
        { 0x111,  800,  656,  752,  525,  490,  492, 0x03,  25175000ul },
        { 0x118, 1376, 1072, 1168,  808,  769,  772, 0x04,  94500000ul },
        { 0x11a, 1688, 1328, 1440, 1066, 1025, 1028, 0x08, 108000000ul },
        { 0x107, 1728, 1344, 1504, 1072, 1025, 1028, 0x00, 135000000ul },
        { 0x102, 1056,  840,  968,  628,  601,  605, 0x00,  40000000ul },
        { 0x108,  800,  656,  752,  525,  490,  492, 0x00,  25175000ul },
        { 0x126,  528,  420,  464,  628,  601,  605, 0x00,  20000000ul },
        { 0x129,  672,  536,  592,  806,  771,  777, 0x0c,  32500000ul },
        { 0x120,  400,  328,  376,  449,  412,  414, 0x00,  12587500ul },
        { 0x123,  400,  328,  376,  525,  490,  492, 0x00,  12587500ul },
        { 0, 0, 0, 0, 0, 0, 0, 0, 0ul }
    };
    unsigned int i, rc;
    for (i = 0; t[i].mode; i++) {
        say(TAG); say("crtcinfo mode="); log_hex16(t[i].mode); say(" ht="); log_hex16(t[i].ht);
        say(" vt="); log_hex16(t[i].vt); say(" fl="); log_hex8(t[i].fl);
        vbe_set_mode(t[i].mode);
        if ((io_r32(0x5C) & 0x10ul) && !(crtc_r(0x07) & 0x40)) {
            say(" skip (doubled · display end < 512)"); log_nl();
            continue;
        }
        g_ci.ht = t[i].ht; g_ci.hss = t[i].hss; g_ci.hse = t[i].hse;
        g_ci.vt = t[i].vt; g_ci.vss = t[i].vss; g_ci.vse = t[i].vse;
        g_ci.flags = t[i].fl; g_ci.clk = t[i].clk; g_ci.refresh = 0;
        rc = vbe_set_crtc(t[i].mode | 0x0800u, &g_ci);
        say(" ax="); log_hex16(rc); log_nl();
        dump_regs();
    }
    int10_set_mode(0x03);
}

static void probe_all(void)
{
    int10_set_mode(0x03);
    probe("4F03", 0x4F03u, 0, 0, 0);
    probe("4F09/01", 0x4F09u, 0x0001u, 1, 0);
    probe("4F0A/00", 0x4F0Au, 0, 0, 0);
    probe("4F0B/00", 0x4F0Bu, 0, 0, 0);
    probe("4F10/00", 0x4F10u, 0, 0, 0);
    probe("4F15/00", 0x4F15u, 0, 0, 0);
    probe("4F15/01", 0x4F15u, 0x0001u, 0, 0);
    probe("4F20", 0x4F20u, 0, 0, 0);
}

/* ---- §s3-dpms: VBE/PM 4F10 BL=01 «set power state» — which registers the
 * card ROM writes for each state (BH 01 standby · 02 suspend · 04 off · 00 on),
 * and what 4F10 BL=02 reads back.  The full register file is dumped after each
 * set, so the diff against the «on» dump is the ROM's whole DPMS programming.
 * mode < 0x100 = legacy INT10 mode, else a VBE mode. */
static void pm_pass(unsigned int mode)
{
    static const unsigned char st[5] = { 0x00, 0x01, 0x02, 0x04, 0x00 };
    unsigned int i;
    if (mode < 0x100u) int10_set_mode((unsigned char)mode);
    else vbe_set_mode(mode);
    for (i = 0; i < 5; i++) {
        probe("4F10/01", 0x4F10u, (unsigned int)(st[i] << 8) | 0x01u, 0, 0);
        probe("4F10/02", 0x4F10u, 0x0002u, 0, 0);
        say(TAG); say("pm mode="); log_hex16(mode); say(" bh="); log_hex8(st[i]); log_nl();
        dump_regs();
    }
}

/* ---- §vbios-hc: the int10 services the open VBIOS hands to the VMM ----
 * DAC block set/read (1012h/1017h), grey-scale summing (101Bh) and the video
 * state save/restore (1C00h-02h).  Every byte they produce is printed, so a
 * dump of the ROM before and after the move must agree to the byte. */
static unsigned char g_sr[2048];

static void dump_bytes(const char *name, const unsigned char *p, unsigned int n)
{
    unsigned int i;
    for (i = 0; i < n; i++) {
        if ((i & 15) == 0) { say(TAG); say(name); say(" "); log_hex16(i); say(":"); }
        say(" "); log_hex8(p[i]);
        if ((i & 15) == 15 || i + 1 == n) log_nl();
    }
}

static void int10x(unsigned int ax, unsigned int bx, unsigned int cx,
                   unsigned int dx, void __near *buf, union REGS *out)
{
    union REGS r;
    struct SREGS sr;
    segread(&sr);
    sr.es = sr.ds;
    r.w.ax = ax; r.w.bx = bx; r.w.cx = cx; r.w.dx = dx;
    if (buf) { if (ax == 0x1C01u || ax == 0x1C02u) r.w.bx = (unsigned int)buf;
               else r.w.dx = (unsigned int)buf; }
    int86x(0x10, &r, out, &sr);
}

static void svc_tests(void)
{
    union REGS o;
    unsigned int i;

    int10_set_mode(0x03);
    for (i = 0; i < 96; i++) g_sr[i] = (unsigned char)((i * 7 + 3) & 0x3F);
    int10x(0x1012u, 0x10, 32, 0, g_sr, &o);                    /* set 32 entries @10h */
    for (i = 0; i < 768; i++) g_sr[i] = 0xEE;
    int10x(0x1017u, 0, 256, 0, g_sr, &o);                      /* read all 256 */
    dump_bytes("dac", g_sr, 768);
    int10x(0x101Bu, 0x10, 16, 0, 0, &o);                       /* grey 10h-1Fh */
    for (i = 0; i < 96; i++) g_sr[i] = 0xEE;
    int10x(0x1017u, 0x10, 32, 0, g_sr, &o);
    dump_bytes("grey", g_sr, 96);

    int10x(0x1C00u, 0, 7, 0, 0, &o);
    say(TAG); say("1C00 ax="); log_hex16(o.w.ax); say(" bx="); log_hex16(o.w.bx); log_nl();
    for (i = 0; i < sizeof(g_sr); i++) g_sr[i] = 0xEE;
    int10x(0x1C01u, 0, 7, 0, g_sr, &o);
    say(TAG); say("1C01 ax="); log_hex16(o.w.ax); log_nl();
    dump_bytes("save", g_sr, 1024);

    int10_set_mode(0x13);                                      /* disturb everything */
    int10x(0x1C02u, 0, 7, 0, g_sr, &o);
    say(TAG); say("1C02 ax="); log_hex16(o.w.ax); log_nl();
    say(TAG); say("after 1C02 (mode 03 state restored over mode 13)"); log_nl();
    dump_regs();
    for (i = 0; i < 96; i++) g_sr[i] = 0xEE;
    int10x(0x1017u, 0x10, 32, 0, g_sr, &o);
    dump_bytes("dac-after", g_sr, 96);
}

/* ---- main ---- */

static unsigned int g_modes[64];
static unsigned int g_nmodes;

int main(void)
{
    unsigned int rc, i, m;

    say(TAG); say("begin"); log_nl();
    find_card();
    say(TAG); say("card pci="); log_hex32(pci_addr); say(" io="); log_hex16(g_io); log_nl();
    say(TAG); say("POST state (before any mode set)"); log_nl();
    dump_regs();

    g_vib[0] = 'V'; g_vib[1] = 'B'; g_vib[2] = 'E'; g_vib[3] = '2';
    rc = vbe_ctrl_info(g_vib);
    say(TAG); say("4F00 rc="); log_hex16(rc); log_nl();
    if (rc == 0x004Fu) {
        unsigned int ml_off = (unsigned int)g_vib[0x0E] | ((unsigned int)g_vib[0x0F] << 8);
        unsigned int ml_seg = (unsigned int)g_vib[0x10] | ((unsigned int)g_vib[0x11] << 8);
        unsigned int far *ml = (unsigned int far *)MK_FP(ml_seg, ml_off);
        say(TAG); say("modes:");
        g_nmodes = 0;
        while (g_nmodes < 64u && *ml != 0xFFFFu) {
            g_modes[g_nmodes++] = *ml++;
            log_char(' '); log_hex16(g_modes[g_nmodes - 1]);
        }
        log_nl();
    }

    for (i = 0; i < g_nmodes; i++) {
        m = g_modes[i];
        mib_line(m, vbe_mode_info(m, g_mib));
        rc = vbe_set_mode(m);
        say(TAG); say("set mode="); log_hex16(m); say(" rc="); log_hex16(rc); log_nl();
        if (rc == 0x004Fu) dump_regs();
    }

    /* unlisted VBE numbers the ROM still answers (Trio64 had eight) */
    for (m = 0x100u; m <= 0x2FFu; m++) {
        unsigned int j, known = 0;
        for (j = 0; j < g_nmodes; j++) if (g_modes[j] == m) { known = 1; break; }
        if (known) continue;
        rc = vbe_mode_info(m, g_mib);
        if (rc != 0x004Fu) continue;
        mib_line(m, rc);
        rc = vbe_set_mode(m);
        say(TAG); say("set mode="); log_hex16(m); say(" rc="); log_hex16(rc); say(" (unlisted)"); log_nl();
        if (rc == 0x004Fu) dump_regs();
        int10_set_mode(0x03);
    }

    /* native INT10 AH=00 numbers: «exists» = the register file moved from mode 3 */
    {
        unsigned char al, b01, b12, b1a, b1b;
        unsigned long bvp;
        int10_set_mode(0x03);
        b01 = crtc_r(0x01); b12 = crtc_r(0x12); b1a = crtc_r(0x1A); b1b = crtc_r(0x1B);
        bvp = g_io ? io_r32(0x5C) : 0;
        for (al = 0x14; al < 0x80u; al++) {
            int10_set_mode(al);
            if (crtc_r(0x01) != b01 || crtc_r(0x12) != b12 || crtc_r(0x1A) != b1a ||
                crtc_r(0x1B) != b1b || (g_io && io_r32(0x5C) != bvp)) {
                say(TAG); say("set mode=00"); log_hex8(al); say(" (native)"); log_nl();
                dump_regs();
            }
            int10_set_mode(0x03);
        }
    }

    for (i = 0; i < 0x14u; i++) {
        static const unsigned char leg[] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                             0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13 };
        if (i >= sizeof(leg)) break;
        int10_set_mode(leg[i]);
        say(TAG); say("set mode=00"); log_hex8(leg[i]); say(" (legacy)"); log_nl();
        dump_regs();
    }

    probe_all();
    pmi_tests();
    crtc_pass();
    svc_tests();
    pm_pass(0x0003u);
    pm_pass(0x0101u);
    int10_set_mode(0x03);

    say(TAG); say("end"); log_nl();
    return 0;
}
