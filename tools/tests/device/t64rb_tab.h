/*
 * t64rb_tab.h — S3 Trio64 (86C764, PCI 5333:8811) register READBACK judging table.
 *
 * JUDGE = THE SPEC, never an emulator (86Box/QEMU/our VMM are *subjects*, not oracles):
 *   S3 DB014-B "Trio32/Trio64 Integrated Graphics Accelerators" (1995-03)
 *       docs/ref/datasheets/S3-DB014-B-Trio32-Trio64-1995-03.txt
 *   Closed feature list: docs/device/CONFORMANCE-TRIO64.md part A.  Where the
 *   register chapter (14-19) and the Appendix-A table (12906-14100) differ, the
 *   chapter wins (catalog rule).  Our chip is the Trio64 (CR2E = 11H); Trio32-only
 *   bits are left out and say so.
 *   ★Our Trio64 is mostly a port of 86Box vid_s3.c — agreement with 86Box is not
 *   independent evidence.
 *
 * specline: line number in the DB014-B txt of the register's "Address:" header line
 *   (the body follows it); the row comment cites the exact lines a verdict rests on.
 *
 * WHAT IS JUDGED
 *   rw       bits the spec defines as R/W: the written value must read back.
 *   ro_mask/ro_val  bits whose read value the SPEC FIXES (IDs, "=0"/"=1" bits of
 *            read-only registers, DEVSEL "hardwired", PCI "returns 0").
 *   F_ROWR   the row also WRITES the inverse of the ro_mask bits and expects them
 *            unchanged (the spec says "read only").  With F_ROORIG the fixed value is
 *            the value read at the start of the row (a read-only value the spec does
 *            not give: CR2F revision).
 * WHAT IS NOT JUDGED (in neither mask)
 *   - power-on defaults (the real VBIOS POST rewrites them before DOS runs) — CR53's
 *     power-on 00H / reserved b3 is reported by the CR53PO row only;
 *   - reserved bits: 'R' = "write = 0, read = undefined" (6830-6831, 9597, 10183,
 *     10485, 12666), and "Reserved = 0" bits of R/W registers (write-0 obligation;
 *     the read value is not stated);
 *   - runtime status (retrace, sense, interrupt pending, DAC state in a plain row);
 *   - fields the book defines only for the Trio32 (SRB b3, CR65 b4-3);
 *   - bits the book itself contradicts (row comment cites both lines);
 *   - "safety" exclusions: spec R/W bits deliberately left out of rw because a
 *     pattern write could stop or retune a clock, change DRAM timing/bus width,
 *     drive the memory data bus, enable genlock or an IRQ, or move the linear
 *     aperture over RAM (MISC b3-2, SRA b7-5, SRB b0, SR10-SR15, CR32 b4, CR37 b3-0
 *     except b2, CR3A b7, CR50 b2, CR56 b0, CR58 b4/b7, CR59, CR68 b7/b3-0).
 *     Bits outside rw are always written with their original value.
 *
 * DRIVER CONTRACT (same as cl46rb)
 *   normal row : orig = read; write (orig & ~rw) | (pat & rw) for patterns
 *                0 / all / 55.. / AA.. ; expect (rd & rw) == (pat & rw) and
 *                (rd & ro_mask) == ro_val; finally write orig back.
 *   F_NOWRITE  : never write; read once, check ro_mask/ro_val only (rw documents).
 *   F_SILENT   : spec silent/contradictory on readback — value reported, not judged.
 *   F_RPORT    : write port = idx, read port = rport.
 *   F_CLI      : interrupts off for the row (PCI rows that touch decode/BARs).
 *   SP_SPEC    : a behaviour-readback a mask cannot express.  idx = X_* id;
 *                rw = space shown in the row, rport = index shown, width = print width.
 * PREREQUISITES the driver owns (not encoded per row)
 *   CR38=48h, CR39=A5h, SR08=06h first (10035, 10048-10050, 7249; A5 is also what
 *   makes CR36 b7-2 / CR37 / CR68 writable, 9946, 9993, 11107-11108).  CR11 b7=0
 *   (8334-8338), CR33 b1/b4/b6 = 0 (9793-9823) and CR35 b5-4 = 0 (9896-9927) for the
 *   duration; CR32 b4 (INT EN, 9761-9763) = 0 so the CR11 b4/b5 patterns cannot
 *   raise an interrupt.  AR0-ARF through 3C0 b5 (ENB PLT) = 0 (9049-9055), then the
 *   display re-enabled (out 3C0,20h).  Reading 3?A resets the attribute flip-flop
 *   (9023-9024); reading CR45 resets the cursor colour stack pointer (10374-10376).
 *
 * Mode: text mode 3 as the real VBIOS left it.  No MMIO, no linear aperture, no
 * unreal mode — every register is reached through its I/O index or PCI mechanism #1,
 * so the suite runs under the JEMMEX (V86) fixture.
 */
#ifndef T64RB_TAB_H
#define T64RB_TAB_H

/* sp */
#define SP_PORT 0   /* direct I/O port, idx = port */
#define SP_SR   1   /* 3C4/3C5 */
#define SP_CR   2   /* 3D4/3D5 (colour) */
#define SP_GR   3   /* 3CE/3CF */
#define SP_AR   4   /* 3C0/3C1 (driver handles flip-flop & ENB PLT) */
#define SP_PCI  5   /* PCI config of the VGA function, idx = offset, width 8/16/32 */
#define SP_SPEC 6   /* special behaviour row, idx = X_* */
/* flags */
#define F_NOWRITE 0x0001
#define F_WO      0x0002
#define F_RPORT   0x0004
#define F_SILENT  0x0008
#define F_ROWR    0x0010
#define F_ROORIG  0x0020
#define F_CLI     0x0040
/* special rows */
#define X_SR0    1   /* SR0 b1-0 R/W, no function: writing them leaves SR3 alone */
#define X_CR22   2   /* CR22 = CPU latch GR4[1:0] */
#define X_CR24   3   /* CR24 = CR26: b4-0 index, b5 ENV, b6 = 0, b7 follows AFF */
#define X_ARX    4   /* 3C0 read = index in both AFF states; 3C0/3C1 reads do not toggle AFF */
#define X_DAC    5   /* palette 3C7/3C8/3C9 (6-bit) + DAC state 3C7 */
#define X_CR53PO 6   /* CR53 as found (power-on 00H, b3 reserved) — reported only */
#define X_LAWREL 7   /* BAR0 b31-23 == CR59 : CR5A b7 (one register, two views) */
#define X_BAR0   8   /* PCI10 sizing + BAR0 -> CR59/5A and CR59 -> BAR0 propagation */
#define X_ROM    9   /* PCI30 sizing: b31-16 writable */

typedef struct {
    unsigned char  sp;
    unsigned char  width;      /* 8, 16 or 32 */
    unsigned int   idx;        /* port / index / PCI offset / X_* */
    unsigned int   rport;      /* F_RPORT read port; SP_SPEC: index shown */
    unsigned long  rw;         /* SP_SPEC: space shown (SP_*) */
    unsigned long  ro_mask;
    unsigned long  ro_val;
    unsigned int   flags;
    const char    *name;
    unsigned int   specline;   /* DB014-B txt line of the register's "Address:" header */
} rbent_t;

#define RWR (F_ROWR|F_ROORIG)
#define PCW (F_ROWR|F_CLI)

static const rbent_t t64rb_tab[] = {
/* ===== A §1 General registers (14.1) ===== */
{SP_PORT, 8, 0x3C2, 0x3CC, 0xE3UL, 0, 0, F_RPORT, "MISC", 6846},          /* 6852-6895 — b7,b6,b5,b1,b0; b3-2 clock select left out (safety: DCLK change, judged by the clock rows); b4 "Reserved = 0" */
{SP_PORT, 8, 0x3DA, 0x3CA, 0x08UL, 0, 0, F_RPORT, "FCR", 6901},           /* 6905-6916 — only b3 VSSL; b2-0, b7-4 "Reserved = 0" (W/R pair, read value of reserved unstated) */
{SP_PORT, 8, 0x3C2, 0, 0, 0x6FUL, 0x00UL, F_NOWRITE, "ISR0", 6929},       /* 6934-6951 — read only; b3-0, b6-5 "=0" (table 12970/12972 just "Reserved"); b4 SENSE, b7 INT pending runtime; a write is MISC */
{SP_PORT, 8, 0x3DA, 0, 0, 0xC6UL, 0x04UL, F_NOWRITE, "ISR1", 6957},       /* 6962-6994, table 12989-12995 — b1 "=0", b2 "Reserved = 1" (6974), b7-6 "=0"; b0/b3/b5-4 runtime; a write is FCR */
{SP_PORT, 8, 0x3C3, 0, 0, 0, 0, F_SILENT|F_NOWRITE, "3C3", 11014},        /* no 3C3 register in DB014-B: 3C3 is only the setup address when CR65 b2 = 1 (11014-11018, 9366, 9406) — reported only */

/* ===== A §2 Sequencer (14.2) ===== */
{SP_PORT, 8, 0x3C4, 0, 0x1FUL, 0, 0, 0, "SRX", 7009},                    /* 7015-7022 b4-0 index (needed to reach SR18); table 12-1 5089 "3 to 4 bits" contradicts: body wins; b7-5 R */
{SP_SPEC, 8, X_SR0, 0x00, SP_SR, 0, 0, 0, "SR0", 7054},                  /* 7060-7068, table 13003-13004 — b1-0 R/W "no function for the Trio32/Trio64"; b7-2 "=0" */
{SP_SR, 8, 0x01, 0, 0x3DUL, 0, 0, 0, "SR1", 7083},                       /* 7088-7115 — b1 "Reserved = 0", b7-6 "=0" */
{SP_SR, 8, 0x02, 0, 0x0FUL, 0, 0, 0, "SR2", 7121},                       /* 7126-7141 — b7-4 "Reserved = 0" */
{SP_SR, 8, 0x03, 0, 0x3FUL, 0, 0, 0, "SR3", 7147},                       /* 7150-7179 — b7-6 "=0" */
{SP_SR, 8, 0x04, 0, 0x0EUL, 0, 0, 0, "SR4", 7195},                       /* 7200-7232 — b0 "Reserved = 0", b7-4 "=0" */

/* ===== A §6/§7/§9/§10 Extended sequencer SR08-SR18 ===== */
{SP_SR, 8, 0x08, 0, 0x0FUL, 0, 0, F_NOWRITE, "SR08", 7246},              /* 7249-7253 — unlock key xxxx0110; lock judged by the sr08_* rows */
{SP_SR, 8, 0x09, 0, 0x80UL, 0, 0, 0, "SR09", 7259},                      /* 7262-7270 — b7 MMIO-only (MMIO is off: CR53 b4 untouched here); b6-0 R */
{SP_SR, 8, 0x0A, 0, 0x1FUL, 0, 0, 0, "SR0A", 7276},                      /* 7279-7320 — b4-0 P value (only used with CR50 b2 BREQ); b7 2-MCLK writes, b6 pin-50 RAS1 ("must be 1 for 4 MB FPM" 7311), b5 PD bus drive left out (safety).  Table 13049 "RAS1 if CR36_2 is 1 (EDO)" vs 7307-7309 "fast page": b6 out anyway */
{SP_SR, 8, 0x0B, 0, 0xF2UL, 0, 0, 0, "SR0B", 7326},                      /* 7329-7374 — b7-4 alt colour mode, b1 VAFC VCLKI; b0 "DOT = VCLKI" left out (safety: test-only, stops the internal dot clock); b2 R; b3 Trio32 only */
{SP_SR, 8, 0x0D, 0, 0xF1UL, 0, 0, 0, "SR0D", 7380},                      /* 7387-7427 — b7-6/b5-4 DPMS sync control, b0 EN-FEAT; b3-1 R */
{SP_SR, 8, 0x10, 0, 0x7FUL, 0, 0, F_NOWRITE, "SR10", 7433},              /* 7436-7451 — MCLK N/R; random MCLK can corrupt VRAM; b7 R */
{SP_SR, 8, 0x11, 0, 0x7FUL, 0, 0, F_NOWRITE, "SR11", 7457},              /* 7460-7472 — MCLK M; b7 R */
{SP_SR, 8, 0x12, 0, 0x7FUL, 0, 0, F_NOWRITE, "SR12", 7485},              /* 7488-7506 — DCLK N b4-0, R b6-5 (2 bits, 3775-3778), b7 R; load rules judged by the sr15_ and misc_ rows */
{SP_SR, 8, 0x13, 0, 0x7FUL, 0, 0, F_NOWRITE, "SR13", 7512},              /* 7515-7530 — DCLK M b6-0; b7 R */
{SP_SR, 8, 0x14, 0, 0xFFUL, 0, 0, F_NOWRITE, "SR14", 7544},              /* 7547-7607 — PLL power-down, external MCLK/DCLK select */
{SP_SR, 8, 0x15, 0, 0xFFUL, 0, 0, F_NOWRITE, "SR15", 7613},              /* 7616-7688 — b0/b1/b5 PLL load, b5 "must never be left set" (7672-7673) */
{SP_SR, 8, 0x16, 0, 0, 0, 0, 0, "SR16", 7694},                           /* 7697-7700 — R/W but every bit R (S3 test): nothing to judge */
{SP_SR, 8, 0x17, 0, 0, 0, 0, F_NOWRITE, "SR17", 7715},                   /* 7715 "Read Only", every bit R; table 13109-13110 "R/W" — not written either way */
{SP_SR, 8, 0x18, 0, 0xFFUL, 0, 0, 0, "SR18", 7728},                      /* 7731-7789 — all bits defined (test counter, DAC power-down, LUT write cycle, clock x2 enable) */

/* ===== A §3 CRTC standard CR0-CR18 (14.3) ===== */
{SP_PORT, 8, 0x3D4, 0, 0xFFUL, 0, 0, 0, "CRX", 7813},                    /* 7822-7826 "Bits 7-0 CRTC ADDRESS", table 13121-13122 "7-0" */
{SP_CR, 8, 0x00, 0, 0xFFUL, 0, 0, 0, "CR00", 7858},                      /* 7863-7871 */
{SP_CR, 8, 0x01, 0, 0xFFUL, 0, 0, 0, "CR01", 7877},                      /* 7880-7889 */
{SP_CR, 8, 0x02, 0, 0xFFUL, 0, 0, 0, "CR02", 7904},                      /* 7908-7916 */
{SP_CR, 8, 0x03, 0, 0x7FUL, 0, 0, 0, "CR03", 7922},                      /* 7927-7953 — b7 R */
{SP_CR, 8, 0x04, 0, 0xFFUL, 0, 0, 0, "CR04", 7967},                      /* 7971-7978 */
{SP_CR, 8, 0x05, 0, 0xFFUL, 0, 0, 0, "CR05", 7984},                      /* 7988-8025 — b7 EHB b5 */
{SP_CR, 8, 0x06, 0, 0xFFUL, 0, 0, 0, "CR06", 8031},                      /* 8035-8044 */
{SP_CR, 8, 0x07, 0, 0xFFUL, 0, 0, 0, "CR07", 8050},                      /* 8057-8073 */
{SP_CR, 8, 0x08, 0, 0x7FUL, 0, 0, 0, "CR08", 8088},                      /* 8095-8106 — b7 "Reserved = 0" */
{SP_CR, 8, 0x09, 0, 0xFFUL, 0, 0, 0, "CR09", 8112},                      /* 8116-8136 */
{SP_CR, 8, 0x0A, 0, 0x3FUL, 0, 0, 0, "CR0A", 8149},                      /* 8156-8168 — b7-6 "=0" */
{SP_CR, 8, 0x0B, 0, 0x7FUL, 0, 0, 0, "CR0B", 8174},                      /* 8181-8198 — b7 "=0" */
{SP_CR, 8, 0x0C, 0, 0xFFUL, 0, 0, 0, "CR0C", 8210},                      /* 8216-8217 */
{SP_CR, 8, 0x0D, 0, 0xFFUL, 0, 0, 0, "CR0D", 8223},                      /* 8227-8229 */
{SP_CR, 8, 0x0E, 0, 0xFFUL, 0, 0, 0, "CR0E", 8235},                      /* 8241-8242 (table 13205-13209 "HW cursor colour" contradicted by CR4A/4B 10362-10394) */
{SP_CR, 8, 0x0F, 0, 0xFFUL, 0, 0, 0, "CR0F", 8248},                      /* 8254 */
{SP_CR, 8, 0x10, 0, 0xFFUL, 0, 0, 0, "CR10", 8268},                      /* 8275-8277 */
{SP_CR, 8, 0x11, 0, 0xFFUL, 0, 0, 0, "CR11", 8283},                      /* 8288-8338 — b4/b5 IRQ controls harmless with CR32 b4 = 0 (driver); b7 locks CR0-7 (restored) */
{SP_CR, 8, 0x12, 0, 0xFFUL, 0, 0, 0, "CR12", 8344},                      /* 8347-8356 */
{SP_CR, 8, 0x13, 0, 0xFFUL, 0, 0, 0, "CR13", 8362},                      /* 8366-8388 */
{SP_CR, 8, 0x14, 0, 0x7FUL, 0, 0, 0, "CR14", 8395},                      /* 8403-8419 — b7 "=0" */
{SP_CR, 8, 0x15, 0, 0xFFUL, 0, 0, 0, "CR15", 8425},                      /* 8428-8437 */
{SP_CR, 8, 0x16, 0, 0xFFUL, 0, 0, 0, "CR16", 8451},                      /* 8460-8461 "least significant 8 bits" (8465 "63 scan line units" is a pulse-width remark) */
{SP_CR, 8, 0x17, 0, 0xEFUL, 0, 0, 0, "CR17", 8471},                      /* 8478-8543 — b4 "Reserved = 0" */
{SP_CR, 8, 0x18, 0, 0xFFUL, 0, 0, 0, "CR18", 8558},                      /* 8562-8573 */
{SP_SPEC, 8, X_CR22, 0x22, SP_CR, 0, 0, 0, "CR22L", 8579},               /* 8582-8588 — read only, = CPU latch selected by GR4[1:0]; latches hold the data of the last CPU read (8857-8858, 8996-8998) */
{SP_SPEC, 8, X_CR24, 0x24, SP_CR, 0, 0, 0, "CR24", 8602},                /* 8605-8621 — readable at 24H or 26H; b4-0 index, b5 ENV (= 3C0 b5), b6 "=0", b7 inverted AFF (table 13265-13268 "5-0 index" = same bits) */

/* ===== A §4 Graphics controller (14.4) ===== */
{SP_PORT, 8, 0x3CE, 0, 0x0FUL, 0, 0, 0, "GRX", 8643},                    /* 8650-8656 — b7-4 "Reserved = 0" */
{SP_GR, 8, 0x00, 0, 0x0FUL, 0, 0, 0, "GR0", 8692},                       /* 8702-8707 — b7-4 "=0" */
{SP_GR, 8, 0x01, 0, 0x0FUL, 0, 0, 0, "GR1", 8713},                       /* 8722-8727 */
{SP_GR, 8, 0x02, 0, 0x0FUL, 0, 0, 0, "GR2", 8742},                       /* 8750-8758 */
{SP_GR, 8, 0x03, 0, 0x1FUL, 0, 0, 0, "GR3", 8764},                       /* 8772-8803 — b7-5 "=0" */
{SP_GR, 8, 0x04, 0, 0x03UL, 0, 0, 0, "GR4", 8809},                       /* 8819-8826 — b7-2 "=0" */
{SP_GR, 8, 0x05, 0, 0x7BUL, 0, 0, 0, "GR5", 8840},                       /* 8845-8919 — b2, b7 "=0" */
{SP_GR, 8, 0x06, 0, 0x0FUL, 0, 0, 0, "GR6", 8925},                       /* 8932-8965 — b7-4 "=0" */
{SP_GR, 8, 0x07, 0, 0x0FUL, 0, 0, 0, "GR7", 8971},                       /* 8981-8987 */
{SP_GR, 8, 0x08, 0, 0xFFUL, 0, 0, 0, "GR8", 8993},                       /* 9002-9007 */

/* ===== A §5 Attribute controller (14.5), RAMDAC (14.7) ===== */
{SP_SPEC, 8, X_ARX, 0x3C0, SP_PORT, 0, 0, 0, "ARX", 9034},               /* 9021-9028 — index read at 3C0, AFF does not toggle on 3C0/3C1 reads; b4-0 index, b5 ENB PLT; b7-6 R */
{SP_AR, 8, 0x00, 0, 0x3FUL, 0, 0, 0, "AR00", 9087},                      /* 9095-9102 — b7-6 "Reserved = 0" */
{SP_AR, 8, 0x01, 0, 0x3FUL, 0, 0, 0, "AR01", 9087},
{SP_AR, 8, 0x02, 0, 0x3FUL, 0, 0, 0, "AR02", 9087},
{SP_AR, 8, 0x03, 0, 0x3FUL, 0, 0, 0, "AR03", 9087},
{SP_AR, 8, 0x04, 0, 0x3FUL, 0, 0, 0, "AR04", 9087},
{SP_AR, 8, 0x05, 0, 0x3FUL, 0, 0, 0, "AR05", 9087},
{SP_AR, 8, 0x06, 0, 0x3FUL, 0, 0, 0, "AR06", 9087},
{SP_AR, 8, 0x07, 0, 0x3FUL, 0, 0, 0, "AR07", 9087},
{SP_AR, 8, 0x08, 0, 0x3FUL, 0, 0, 0, "AR08", 9087},
{SP_AR, 8, 0x09, 0, 0x3FUL, 0, 0, 0, "AR09", 9087},
{SP_AR, 8, 0x0A, 0, 0x3FUL, 0, 0, 0, "AR0A", 9087},
{SP_AR, 8, 0x0B, 0, 0x3FUL, 0, 0, 0, "AR0B", 9087},
{SP_AR, 8, 0x0C, 0, 0x3FUL, 0, 0, 0, "AR0C", 9087},
{SP_AR, 8, 0x0D, 0, 0x3FUL, 0, 0, 0, "AR0D", 9087},
{SP_AR, 8, 0x0E, 0, 0x3FUL, 0, 0, 0, "AR0E", 9087},
{SP_AR, 8, 0x0F, 0, 0x3FUL, 0, 0, 0, "AR0F", 9087},
{SP_AR, 8, 0x10, 0, 0xEFUL, 0, 0, 0, "AR10", 9115},                      /* 9122-9185 — b4 "=0" */
{SP_AR, 8, 0x11, 0, 0xFFUL, 0, 0, 0, "AR11", 9191},                      /* 9198-9201 — 8-bit border colour */
{SP_AR, 8, 0x12, 0, 0x3FUL, 0, 0, 0, "AR12", 9207},                      /* 9215-9244 — b7-6 "=0" */
{SP_AR, 8, 0x13, 0, 0x0FUL, 0, 0, 0, "AR13", 9250},                      /* 9261-9282 — b7-4 "=0" */
{SP_AR, 8, 0x14, 0, 0x0FUL, 0, 0, 0, "AR14", 9299},                      /* 9307-9319 — b7-4 "=0" */
{SP_PORT, 8, 0x3C6, 0, 0xFFUL, 0, 0, 0, "DACMSK", 9428},                 /* 9431-9441 */
{SP_PORT, 8, 0x3C7, 0, 0, 0xFCUL, 0x00UL, F_NOWRITE, "DACST", 9489},     /* 9493-9505 — read only; b7-2 "=0"; b1-0 runtime; a write is the DAC read index */
{SP_PORT, 8, 0x3C8, 0, 0xFFUL, 0, 0, F_NOWRITE, "DACWX", 9511},          /* 9517-9549 — a write starts a palette write sequence; read may be GIP data (CR55 b2) */
{SP_SPEC, 32, X_DAC, 0x3C9, SP_PORT, 0, 0, 0, "DAC", 9555},              /* 9457-9462, 9496-9499, 9517-9522, 9558-9559 — LUT entry FFh, 3 x 6 bits; DAC state 00 write / 11 read */

/* ===== A §6 Chip ID / locks / compatibility (15) ===== */
{SP_CR, 8, 0x2D, 0, 0, 0xFFUL, 0x88UL, F_ROWR, "CR2D", 9603},            /* 9604-9612 read only, "same value as the upper byte of the PCI Device ID" = 88H (12703 8811H); table 13416 "B8H" contradicts: body wins */
{SP_CR, 8, 0x2E, 0, 0, 0xFFUL, 0x11UL, F_ROWR, "CR2E", 9617},            /* 9618-9627, 13418, 4855-4857 — read only, 11H = Trio64 */
{SP_CR, 8, 0x2F, 0, 0, 0xFFUL, 0, RWR, "CR2F", 9642},                    /* 9643-9649 — read only revision; value "See description" (none given) */
{SP_CR, 8, 0x30, 0, 0, 0xF0UL, 0xE0UL, F_ROWR, "CR30", 9654},            /* 9655-9664 E1H, 9657 "EH in the upper nibble", 4843-4845 (and al,0F0h / cmp al,0E0h) — read only; table 13422-13423 swaps the nibbles: body wins; lower nibble = stepping, not judged */
{SP_CR, 8, 0x31, 0, 0x7FUL, 0, 0, 0, "CR31", 9669},                      /* 9672-9732 — b7 R */
{SP_CR, 8, 0x32, 0, 0x40UL, 0, 0, 0, "CR32", 9738},                      /* 9744-9778 — b6; b4 INT EN left out (safety: stray IRQ); b7, b5, b3-0 R */
{SP_CR, 8, 0x33, 0, 0x7AUL, 0, 0, 0, "CR33", 9784},                      /* 9787-9825 — b6,b5,b4,b3,b1; b7, b2, b0 R */
{SP_CR, 8, 0x34, 0, 0x17UL, 0, 0, 0, "CR34", 9831},                      /* 9834-9862 — b4, b2-0; b7-5, b3 R */
{SP_CR, 8, 0x35, 0, 0x3FUL, 0, 0, 0, "CR35", 9877},                      /* 9880-9929 — b7-6 R; b5-4 timing locks (restored) */
{SP_CR, 8, 0x36, 0, 0, 0x03UL, 0x02UL, F_ROWR, "CR36", 9943},            /* 9946 "Bits 1-0 are read only", 9955-9959 10 = PCI local bus (table 13474 "R"); b7-2 strap (memory size/type) never changed — written with their own value */
{SP_CR, 8, 0x37, 0, 0xF4UL, 0, 0, 0, "CR37", 9990},                      /* 9993-10018 — b7-5 monitor ID, b4 VL-Bus snoop, b2 VL-Bus ROM size; b0 (VL-Bus enable), b1 (0 = test mode, all outputs tri-stated, 10004) and b3 (0 = external clocks, 10010) left out (safety) */
{SP_CR, 8, 0x38, 0, 0xFFUL, 0, 0, F_NOWRITE, "CR38", 10032},             /* 10035-10039 — lock key 01xx10xx; judged by the cr38_* rows */
{SP_CR, 8, 0x39, 0, 0xFFUL, 0, 0, F_NOWRITE, "CR39", 10045},             /* 10048-10050 — lock key 101xxxxx / A5H; judged by the cr39_* rows */
{SP_CR, 8, 0x3A, 0, 0x3FUL, 0, 0, 0, "CR3A", 10067},                     /* 10070-10112 — b6 R; b7 left out: "CR66 b7 must be set to 1 before this bit is set to 1" (10112) */
{SP_CR, 8, 0x3B, 0, 0xFFUL, 0, 0, 0, "CR3B", 10125},                     /* 10128-10140 */
{SP_CR, 8, 0x3C, 0, 0xFFUL, 0, 0, 0, "CR3C", 10146},                     /* 10149-10157 */

/* ===== A §6/§3/§8 System control CR40-CR4F (16) ===== */
{SP_CR, 8, 0x40, 0, 0x11UL, 0, 0, 0, "CR40", 10190},                     /* 10193-10212 — b4 RDY CTL, b0 EN ENH; b3-1 R; b5 "Reserved = 1", b7-6 "Reserved = 00b" (R/W register: write obligations, kept) */
{SP_CR, 8, 0x41, 0, 0xFFUL, 0, 0, 0, "CR41", 10227},                     /* 10230-10235 — BIOS flag */
{SP_CR, 8, 0x42, 0, 0x20UL, 0, 0, 0, "CR42", 10241},                     /* 10244-10256 — only b5 interlace */
{SP_CR, 8, 0x43, 0, 0x84UL, 0, 0, 0, "CR43", 10262},                     /* 10265-10287 — b7, b2 */
{SP_CR, 8, 0x45, 0, 0x11UL, 0, 0, 0, "CR45", 10293},                     /* 10296-10315 — b4, b0; reading resets the colour stack pointer */
{SP_CR, 8, 0x46, 0, 0x07UL, 0, 0, 0, "CR46", 10321},                     /* 10324-10331 — X bits 10-8 */
{SP_CR, 8, 0x47, 0, 0xFFUL, 0, 0, 0, "CR47", 10321},                     /* 10324-10329 — X bits 7-0 */
{SP_CR, 8, 0x48, 0, 0x07UL, 0, 0, 0, "CR48", 10347},                     /* 10350-10358 — Y bits 10-8 (writing it registers X/Y, 10356) */
{SP_CR, 8, 0x49, 0, 0xFFUL, 0, 0, 0, "CR49", 10347},                     /* 10350-10355 — Y bits 7-0 */
{SP_CR, 8, 0x4A, 0, 0xFFUL, 0, 0, F_SILENT, "CR4A", 10364},              /* 10372-10377 — 3-deep write stack; read semantics not stated */
{SP_CR, 8, 0x4B, 0, 0xFFUL, 0, 0, F_SILENT, "CR4B", 10383},              /* 10389-10394 — same stack question */
{SP_CR, 8, 0x4C, 0, 0x0FUL, 0, 0, 0, "CR4C", 10406},                     /* 10409-10416 "Bits 11-0" (4 bits in CR4C) vs table 13589 "12-0": body wins, b4 not judged */
{SP_CR, 8, 0x4D, 0, 0xFFUL, 0, 0, 0, "CR4D", 10406},                     /* 10409-10414 */
{SP_CR, 8, 0x4E, 0, 0x3FUL, 0, 0, 0, "CR4E", 10422},                     /* 10425-10435 — b7-6 R */
{SP_CR, 8, 0x4F, 0, 0x3FUL, 0, 0, 0, "CR4F", 10441},                     /* 10444-10464 — b7-6 R */

/* ===== A §7/§9/§11 System extension CR50-CR6C (17) ===== */
{SP_CR, 8, 0x50, 0, 0xF1UL, 0, 0, 0, "CR50", 10492},                     /* 10495-10540 — b7-6, b5-4, b0; b2 BREQ/BGNT left out (safety: shared-bus arbitration); b3, b1 R */
{SP_CR, 8, 0x51, 0, 0x3FUL, 0, 0, 0, "CR51", 10546},                     /* 10549-10571 — b7-6 R */
{SP_CR, 8, 0x52, 0, 0xFFUL, 0, 0, 0, "CR52", 10589},                     /* 10592-10599 — BIOS flag */
{SP_CR, 8, 0x53, 0, 0x51UL, 0, 0, 0, "CR53", 10605},                     /* 10608-10631 — b6 nibble swap, b4 MMIO enable, b0 write per bit; b7, b5, b3-1 R (no memory access during the row) */
{SP_SPEC, 8, X_CR53PO, 0x53, SP_CR, 0, 0, 0, "CR53PO", 10606},           /* 10606 power-on 00H, 10617 b3 R — the value POST/DOS left is reported, not judged */
{SP_CR, 8, 0x54, 0, 0xF8UL, 0, 0, 0, "CR54", 10645},                     /* 10648-10658 — b7-3 M parameter; b2-0 R */
{SP_CR, 8, 0x55, 0, 0x94UL, 0, 0, 0, "CR55", 10664},                     /* 10667-10705 — b7, b4, b2; b6-5, b3, b1-0 R */
{SP_CR, 8, 0x56, 0, 0x1EUL, 0, 0, 0, "CR56", 10711},                     /* 10714-10745 — b4-1; b0 remote (genlock) mode left out (safety: VSYNC becomes an input); b7-5 R */
{SP_CR, 8, 0x57, 0, 0xFFUL, 0, 0, 0, "CR57", 10761},                     /* 10764-10771 */
{SP_CR, 8, 0x58, 0, 0x0BUL, 0, 0, 0, "CR58", 10777},                     /* 10780-10823 — b3, b1-0; b4 ENB LA (aperture/A000 decode, 10804-10806) and b7 RAS precharge left out (safety); b6-5, b2 R */
{SP_CR, 8, 0x59, 0, 0xFFUL, 0, 0, F_NOWRITE, "CR59", 10829},             /* 10835-10854 — = BAR0 b31-24: a write moves the aperture (relation judged by LAWREL / PCI10 rows) */
{SP_CR, 8, 0x5A, 0, 0x7FUL, 0, 0, 0, "CR5A", 10829},                     /* 10835-10848 — b6-0 = window bits 22-16 (R/W); b7 = BAR0 b23 (10850-10854) kept */
{SP_CR, 8, 0x5C, 0, 0xFFUL, 0, 0, 0, "CR5C", 10874},                     /* 10877-10884 — general output port, "user definable" R/W */
{SP_CR, 8, 0x5D, 0, 0xFFUL, 0, 0, 0, "CR5D", 10890},                     /* 10893-10916 */
{SP_CR, 8, 0x5E, 0, 0x57UL, 0, 0, 0, "CR5E", 10929},                     /* 10932-10951 — b7, b5, b3 R */
{SP_CR, 8, 0x60, 0, 0xFFUL, 0, 0, 0, "CR60", 10957},                     /* 10960-10968 */
{SP_CR, 8, 0x63, 0, 0xFFUL, 0, 0, 0, "CR63", 10983},                     /* 10989-10998 — effective only in remote mode */
{SP_CR, 8, 0x65, 0, 0x04UL, 0, 0, 0, "CR65", 11004},                     /* 11007-11026 — b2 3C3 setup address; b4-3 Trio32 only (table 13727-13728 "7-5"/"7-3" contradicts); b7-5, b1-0 R */
{SP_CR, 8, 0x66, 0, 0xC0UL, 0, 0, 0, "CR66", 11040},                     /* 11043-11058 — b7 PCI disconnect, b6 PA tri-state; b5-0 R */
{SP_CR, 8, 0x67, 0, 0xF1UL, 0, 0, 0, "CR67", 11064},                     /* 11067-11097 — b7-4 colour mode, b0 VCLK phase; b3-1 R */
{SP_CR, 8, 0x68, 0, 0x70UL, 0, 0, 0, "CR68", 11103},                     /* 11106-11157 — b6-4 monitor info; b7 memory bus width and b3-0 DRAM timing left out (safety); table 13738-13739 "b0 / b1 Reserved" vs body b1-0 */
{SP_CR, 8, 0x69, 0, 0x0FUL, 0, 0, 0, "CR69", 11163},                     /* 11166-11177 "Bits 3-0" vs table 13745 "4-0": body wins, b4 not judged */
{SP_CR, 8, 0x6A, 0, 0x3FUL, 0, 0, 0, "CR6A", 11183},                     /* 11186-11200 — b7-6 R */
{SP_CR, 8, 0x6B, 0, 0xFFUL, 0, 0, 0, "CR6B", 11213},                     /* 11216-11221 — R/W BIOS flag 3 */
{SP_CR, 8, 0x6C, 0, 0xFFUL, 0, 0, 0, "CR6C", 11227},                     /* 11230-11235 — R/W BIOS flag 4 */

/* ===== A §12 PCI configuration space (19) ===== */
{SP_SPEC, 32, X_LAWREL, 0x10, SP_PCI, 0, 0, 0, "LAWREL", 10850},          /* 10850-10852, 12802-12805 — BAR0 b31-24 = CR59, b23 = CR5A b7 */
{SP_PCI, 32, 0x00, 0, 0, 0xFFFFFFFFUL, 0x88115333UL, PCW, "PCI00", 12673}, /* 12673-12682 vendor 5333H, 12702-12712 device 8811H — read only */
{SP_PCI, 16, 0x04, 0, 0x0023UL, 0, 0, F_CLI, "PCI04", 12718},            /* 12723-12743 — b5 DAC SNP, b1 MEM, b0 I/O; b15-6, b4-2 R */
{SP_PCI, 16, 0x06, 0, 0, 0x0600UL, 0x0200UL, PCW, "PCI06", 12758},        /* 12766-12767 — DEVSEL "01 = Medium (hardwired)"; b8-0, b15-11 R */
{SP_PCI, 32, 0x08, 0, 0, 0xFFFFFF00UL, 0x03000000UL, PCW, "PCI08", 12775}, /* 12775-12784 — read only, class 03/00/00; "30000H" (12776) and "3000000H" (12778) both give it; revision not judged */
{SP_PCI, 32, 0x0C, 0, 0, 0xFFFFFFFFUL, 0, PCW, "PCI0C", 12662},           /* 12662-12664 "supports or returns 0 for the first 64 bytes" — no register described at 0C-0F */
{SP_SPEC, 32, X_BAR0, 0x10, SP_PCI, 0, 0, 0, "PCI10", 12797},             /* 12807-12825 — b3-0 hardwired 0, b31-23 base (8 MB), b22-4 R */
{SP_PCI, 32, 0x14, 0, 0, 0xFFFFFFFFUL, 0, PCW, "PCI14", 12662},           /* 12662-12664 — not described: returns 0 */
{SP_PCI, 32, 0x18, 0, 0, 0xFFFFFFFFUL, 0, PCW, "PCI18", 12662},
{SP_PCI, 32, 0x1C, 0, 0, 0xFFFFFFFFUL, 0, PCW, "PCI1C", 12662},
{SP_PCI, 32, 0x20, 0, 0, 0xFFFFFFFFUL, 0, PCW, "PCI20", 12662},
{SP_PCI, 32, 0x24, 0, 0, 0xFFFFFFFFUL, 0, PCW, "PCI24", 12662},
{SP_PCI, 32, 0x28, 0, 0, 0xFFFFFFFFUL, 0, PCW, "PCI28", 12662},
{SP_PCI, 32, 0x2C, 0, 0, 0xFFFFFFFFUL, 0, PCW, "PCI2C", 12662},           /* subsystem IDs not described: returns 0 */
{SP_SPEC, 32, X_ROM, 0x30, SP_PCI, 0, 0, 0, "PCI30", 12836},              /* 12838-12853 — b31-16 base, b0 ADE; b15-1 R */
{SP_PCI, 32, 0x34, 0, 0, 0xFFFFFFFFUL, 0, PCW, "PCI34", 12662},
{SP_PCI, 32, 0x38, 0, 0, 0xFFFFFFFFUL, 0, PCW, "PCI38", 12662},
{SP_PCI, 8, 0x3C, 0, 0xFFUL, 0, 0, F_CLI, "PCI3C", 12859},                /* 12862-12869 — interrupt line R/W */
{SP_PCI, 8, 0x3D, 0, 0, 0xFFUL, 0x01UL, PCW, "PCI3D", 12884},             /* 12885-12893 — hardwired 01H (INTA) */
{SP_PCI, 16, 0x3E, 0, 0, 0xFFFFUL, 0, PCW, "PCI3E", 12662},               /* min grant / max latency not described: returns 0 */
};
#define T64RB_N (sizeof(t64rb_tab)/sizeof(t64rb_tab[0]))

#undef RWR
#undef PCW
#endif /* T64RB_TAB_H */
