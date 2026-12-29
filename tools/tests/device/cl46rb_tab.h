/*
 * cl46rb_tab.h — Cirrus Logic CL-GD5446 (PCI 1013:00B8) register READBACK judging table.
 *
 * JUDGE = THE SPEC, never an emulator (86Box/QEMU/our VMM are *subjects*, not oracles):
 *   CL-GD5446 Technical Reference Manual (Cirrus Logic, November 1996)
 *       docs/ref/datasheets/Cirrus-CL-GD5446-TRM.txt
 *   Closed register list: docs/device/CONFORMANCE-GD5446.md part A (+ the BitBLT
 *   parameter registers of part B §2-§6 and the video-window/capture registers of
 *   part C, which are plain R/W through 3CF/3D5 as well).  Where the IBM-VGA
 *   compatibility chapter (4) and an extension chapter (5-9) differ, the extension
 *   chapter wins (catalog rule).
 *   ★Revision A semantics (our card: BAR0 16 MB, no PCI14 BAR) and configuration
 *   strap CF3=1 (VGA relocation / GPIO off), as the catalog fixes.
 *
 * specline: line number in the TRM txt of the register's section header (its body
 *   starts there); the row comment cites the exact lines a verdict rests on.
 *
 * WHAT IS JUDGED
 *   rw       bits the spec defines as R/W: the written value must read back.
 *   ro_mask/ro_val  bits whose read value the SPEC FIXES (IDs, "always returns 0",
 *            DEVSEL "01", Rev A reserved PCI dwords = 0).
 *   F_ROWR   the row also WRITES the inverse of the ro_mask bits and expects them
 *            unchanged — the spec says "read only" (writes have no effect).  With
 *            F_ROORIG the fixed value is the value read at the start of the row
 *            (read-only bits whose value is a strap / live state the spec does not
 *            give: SRF b2 = CF[9], CR25, CR22/24/26, PCI3D = CF14 ...).
 * WHAT IS NOT JUDGED (in neither mask)
 *   - power-on / reset defaults (the real VBIOS POST rewrites them before DOS);
 *   - "Reserved" bits (the TRM never states their read value) and bits of fields the
 *     TRM table does not list (GR21 b7-5, GR23 b7-3 ...);
 *   - runtime status (retrace, DAC sense, SG status, VREF, line counter in a plain
 *     row — the line counter has its own special row);
 *   - bits the TRM itself contradicts (row comment cites both lines);
 *   - "safety" exclusions: spec R/W bits deliberately left out of rw because a pattern
 *     write could stop a clock, change DRAM timing/config, start a capture that writes
 *     VRAM, enable an IRQ or blank host access (MISC b3-2, SRF b7/b4-3, SR17 b7/b1,
 *     SR18 b5, GRE b4-3, GR17 b2, GR18 b6-4/b2-0, CR3E b0, CR3F b1, CR50 b1-0,
 *     CR51 b3).  The row comment says so.  Bits outside rw are always written with
 *     their original value, so an exclusion is never touched.
 *
 * DRIVER CONTRACT
 *   normal row : orig = read; write (orig & ~rw) | (pat & rw) for patterns
 *                0 / all / 55.. / AA.. ; expect (rd & rw) == (pat & rw) and
 *                (rd & ro_mask) == ro_val; finally write orig back.
 *   F_NOWRITE  : never write; read once, check ro_mask/ro_val only (rw documents).
 *   F_WO       : write-only, no readback defined — coverage row, nothing judged.
 *   F_SILENT   : spec silent/contradictory on readback — value reported, not judged.
 *   F_RPORT    : write port = idx, read port = rport.
 *   F_CLI      : interrupts off for the row (PCI rows that touch decode/BARs).
 *   F_VCLK     : VCLK numerator/denominator: RONLY when it is the VCLK MISC[3:2]
 *                currently selects (writing the live synthesizer is a clock change).
 *   F_GRB2     : GRB[2]=1 for the row (GR0/GR1 extended to 8 bits, TRM 11691-11692).
 *   SP_SPEC    : a behaviour-readback the table cannot express (key, hidden DAC,
 *                palette, latch, toggle, line counter, BAR sizing ...).  idx = X_* id;
 *                rw = space shown in the row, rport = index shown, width = print width.
 * PREREQUISITES the driver owns (not encoded per row)
 *   SR6=12h first (TRM 10612-10613: SR6 locks nothing on the 5446, but older parts
 *   gated on it); CR11 b7=0 (CR0-7 write protect, 6346-6349) and CR3 b7=1 (CR10/CR11
 *   readable, 5659-5660) for the duration; AR0-ARF through 3C0 b5 (PAS) = 0, then
 *   video re-enabled (out 3C0,20h); every 3C6 access is preceded by a 3C8 read so the
 *   hidden-DAC sequencer (12647-12649) is never armed by accident (the reset itself is
 *   spec-silent; all known implementations reset on 3C7/3C8/3C9 access).
 *
 * Mode: text mode 3 as the real VBIOS left it.
 */
#ifndef CL46RB_TAB_H
#define CL46RB_TAB_H

/* sp */
#define SP_PORT 0   /* direct I/O port, idx = port */
#define SP_SR   1   /* 3C4/3C5 */
#define SP_CR   2   /* 3D4/3D5 (colour) */
#define SP_GR   3   /* 3CE/3CF */
#define SP_AR   4   /* 3C0/3C1 (driver handles flip-flop & PAS) */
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
#define F_VCLK    0x0080
#define F_GRB2    0x0100
/* special rows */
#define X_SR6    1   /* key: 12h -> 12h, anything else -> FFh */
#define X_SR10L  2   /* SR10 low 3 bits via 3C4 readback (silent) */
#define X_HDR    3   /* hidden DAC: 4 x 3C6 read, 5th access = HDR */
#define X_DAC    4   /* palette 3C7/3C8/3C9 (6-bit) + DAC state 3C7 */
#define X_CR22   5   /* CR22 = latch GR4[1:0] */
#define X_CR24   6   /* CR24 b7 = attribute flip-flop */
#define X_CR26   7   /* CR26 b5-0 = ARX */
#define X_LINE   8   /* GR17[1:0]:GR16 = running vertical line counter */
#define X_GRBCLR 9   /* GRB[2] 1->0 clears GR0[7:4]/GR1[7:4] (GR0B writes only) */
#define X_GR33WP 10  /* GR33 write-protected while GRE[5]=0 and GR31[7]=0 */
#define X_BAR0   11  /* PCI10 sizing: FFFFFFFF -> FF000000 (Rev A 16 MB) */
#define X_ROM    12  /* PCI30 sizing: b31-15 writable (32 KB) */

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
    unsigned int   specline;   /* TRM txt line of the register's section header */
} rbent_t;

#define RWR (F_ROWR|F_ROORIG)

static const rbent_t cl46rb_tab[] = {
/* ===== A §1 General registers ===== */
{SP_PORT, 8, 0x3C2, 0x3CC, 0xE3UL, 0, 0, F_RPORT, "MISC", 4642},       /* §4.5 4648-4656, 4694-4749 — b7,b6,b5,b1,b0; b3-2 VCLK select left out (safety: clock change); b4 Reserved */
{SP_PORT, 8, 0x3DA, 0x3CA, 0x08UL, 0, 0, F_RPORT, "FC", 4753},         /* §4.6 4759-4775 — only b3 defined; b7-4, b2-0 Reserved */
{SP_PORT, 8, 0x3C2, 0, 0, 0, 0, F_NOWRITE, "FEAT", 4788},              /* §4.7 4794-4813 — read only; b7 IRQ pending, b4 DAC sense runtime; rest Reserved (value unstated) */
{SP_PORT, 8, 0x3DA, 0, 0, 0, 0, F_NOWRITE, "STAT", 4826},              /* §4.8 4832-4870 — read only; b5-4 diag, b3, b0 runtime; b7-6, b2-1 Reserved; read resets AFF */
{SP_PORT, 8, 0x3C3, 0, 0, 0xFFUL, 0, RWR|F_CLI, "3C3", 4558},          /* §4.3 4569-4570 — "not accessible when configured for PCI": a write must not change what reads back */

/* ===== A §2 Sequencer SR0-SR4 (+SR5) ===== */
{SP_PORT, 8, 0x3C4, 0, 0x1FUL, 0, 0, 0, "SRX", 5060},                  /* §4.14 5066-5072 — b4-0 index; b7-5 Reserved (SR10/SR11 alias, own row) */
{SP_SR, 8, 0x00, 0, 0x03UL, 0, 0, F_NOWRITE, "SR0", 5095},              /* §4.15 5101-5119 — b1-0 R/W but b0 1->0 clears SR3 (side effect, 5118-5119): not written */
{SP_SR, 8, 0x01, 0, 0x3DUL, 0, 0, 0, "SR1", 5130},                      /* §4.16 5136-5180 — b1, b7-6 Reserved */
{SP_SR, 8, 0x02, 0, 0x0FUL, 0, 0, 0, "SR2", 5191},                      /* §4.17 5197-5213 — b7-4 Reserved (GRB[2] 8-bit extension, 11693: readback width unstated) */
{SP_SR, 8, 0x03, 0, 0x3FUL, 0, 0, 0, "SR3", 5224},                      /* §4.18 5230-5237 — b7-6 Reserved */
{SP_SR, 8, 0x04, 0, 0x0EUL, 0, 0, 0, "SR4", 5325},                      /* §4.19 5331-5361 — b0, b7-4 Reserved */
{SP_SR, 8, 0x05, 0, 0, 0, 0, F_SILENT, "SR5", 5060},                    /* §4.14 5076-5077 — index 5 defined in no chapter */

/* ===== A §3 CRTC CR0-CR18, CR22/24/26 ===== */
{SP_PORT, 8, 0x3D4, 0, 0x7FUL, 0, 0, 0, "CRX", 5374},                  /* §4.20 5380-5387 "[5:0]" vs CR50-CR5E (9227-9816) — extension wins: b6-0; b7 Reserved */
{SP_CR, 8, 0x00, 0, 0xFFUL, 0, 0, 0, "CR0", 5516},                      /* §4.21 5522-5545 */
{SP_CR, 8, 0x01, 0, 0xFFUL, 0, 0, 0, "CR1", 5558},                      /* §4.22 5564-5586 */
{SP_CR, 8, 0x02, 0, 0xFFUL, 0, 0, 0, "CR2", 5599},                      /* §4.23 5605-5622 */
{SP_CR, 8, 0x03, 0, 0xFFUL, 0, 0, 0, "CR3", 5637},                      /* §4.24 5643-5705 — b7 Compatible Read (driver holds 1 between rows) */
{SP_CR, 8, 0x04, 0, 0xFFUL, 0, 0, 0, "CR4", 5720},                      /* §4.25 5725-5745 (no Access Type line; all bits a field) */
{SP_CR, 8, 0x05, 0, 0xFFUL, 0, 0, 0, "CR5", 5760},                      /* §4.26 5766-5823 */
{SP_CR, 8, 0x06, 0, 0xFFUL, 0, 0, 0, "CR6", 5838},                      /* §4.27 5844-5862 */
{SP_CR, 8, 0x07, 0, 0xFFUL, 0, 0, 0, "CR7", 5877},                      /* §4.28 5883-5919 */
{SP_CR, 8, 0x08, 0, 0x7FUL, 0, 0, 0, "CR8", 5932},                      /* §4.29 5938-5976 — b7 Reserved (5956 "10-bit field" = 2-bit typo) */
{SP_CR, 8, 0x09, 0, 0xFFUL, 0, 0, 0, "CR9", 5989},                      /* §4.30 5995-6023 */
{SP_CR, 8, 0x0A, 0, 0x3FUL, 0, 0, 0, "CRA", 6038},                      /* §4.31 6044-6067 — b7-6 Reserved */
{SP_CR, 8, 0x0B, 0, 0x7FUL, 0, 0, 0, "CRB", 6080},                      /* §4.32 6086-6110 — b7 Reserved */
{SP_CR, 8, 0x0C, 0, 0xFFUL, 0, 0, 0, "CRC", 6123},                      /* §4.33 6129-6148 */
{SP_CR, 8, 0x0D, 0, 0xFFUL, 0, 0, 0, "CRD", 6163},                      /* §4.34 6169-6188 */
{SP_CR, 8, 0x0E, 0, 0xFFUL, 0, 0, 0, "CRE", 6203},                      /* §4.35 6209-6231 */
{SP_CR, 8, 0x0F, 0, 0xFFUL, 0, 0, 0, "CRF", 6246},                      /* §4.36 6252-6270 */
{SP_CR, 8, 0x10, 0, 0xFFUL, 0, 0, 0, "CR10", 6285},                     /* §4.37 6291-6308 — readable only with CR3[7]=1 (5659-5660, driver) */
{SP_CR, 8, 0x11, 0, 0xFFUL, 0, 0, 0, "CR11", 6323},                     /* §4.38 6329-6383 — b5/b4 IRQ bits harmless with GR17[2]=0 (11970-11974); b7 locks CR0-7 (restored) */
{SP_CR, 8, 0x12, 0, 0xFFUL, 0, 0, 0, "CR12", 6398},                     /* §4.39 6404-6420 */
{SP_CR, 8, 0x13, 0, 0xFFUL, 0, 0, 0, "CR13", 6435},                     /* §4.40 6441-6462 */
{SP_CR, 8, 0x14, 0, 0x7FUL, 0, 0, 0, "CR14", 6475},                     /* §4.41 6481-6509 — b7 Reserved */
{SP_CR, 8, 0x15, 0, 0xFFUL, 0, 0, 0, "CR15", 6522},                     /* §4.42 6528-6545 */
{SP_CR, 8, 0x16, 0, 0xFFUL, 0, 0, 0, "CR16", 6560},                     /* §4.43 6566-6585 — all 8 bits a field */
{SP_CR, 8, 0x17, 0, 0xEFUL, 0, 0, 0, "CR17", 6600},                     /* §4.44 6606-6665 — b4 Reserved */
{SP_CR, 8, 0x18, 0, 0xFFUL, 0, 0, 0, "CR18", 6678},                     /* §4.45 6684-6705 */
{SP_CR, 8, 0x22, 0, 0, 0xFFUL, 0, RWR, "CR22", 6720},                   /* §4.46 6724, 6741 — read only: a write must not change it */
{SP_SPEC, 8, X_CR22, 0x22, SP_CR, 0, 0, 0, "CR22L", 6720},             /* §4.46 6741-6743 — = latch GR4[1:0], loaded by CPU display-memory reads */
{SP_CR, 8, 0x24, 0, 0, 0x80UL, 0, RWR, "CR24", 6756},                   /* §4.47 6760, 6767 — read only (b6-0 Reserved) */
{SP_SPEC, 8, X_CR24, 0x24, SP_CR, 0, 0, 0, "CR24T", 6756},             /* §4.47 6769-6772 — b7 1 = data next, 0 = index next */
{SP_CR, 8, 0x26, 0, 0, 0x3FUL, 0, RWR, "CR26", 6788},                   /* §4.48 6792, 6804 — read only (b7-6 Reserved) */
{SP_SPEC, 8, X_CR26, 0x26, SP_CR, 0, 0, 0, "CR26I", 6788},             /* §4.48 6809-6814 — b5 = ARX[5], b4-0 = ARX[4:0] */

/* ===== A §4 Graphics controller GR0-GR8 ===== */
{SP_PORT, 8, 0x3CE, 0, 0x3FUL, 0, 0, 0, "GRX", 6827},                  /* §4.49 6833-6840 — b7-6 Reserved */
{SP_GR, 8, 0x00, 0, 0x0FUL, 0, 0, 0, "GR0", 6863},                      /* §4.50 6869-6874 b7-4 Reserved vs 6879 "all eight bits" — judged 8-bit only under GRB[2] (GR0X) */
{SP_GR, 8, 0x00, 0, 0xFFUL, 0, 0, F_GRB2, "GR0X", 11629},               /* §8.21 11691 "GR0 is extended from 4 to 8 bits" (GRB[2]=1) */
{SP_GR, 8, 0x01, 0, 0x0FUL, 0, 0, 0, "GR1", 6898},                      /* §4.51 6904-6909 — as GR0 */
{SP_GR, 8, 0x01, 0, 0xFFUL, 0, 0, F_GRB2, "GR1X", 11629},               /* §8.21 11692 "GR1 is extended from 4 to 8 bits" */
{SP_SPEC, 8, X_GRBCLR, 0x0B, SP_GR, 0, 0, 0, "GRBCLR", 11629},         /* §8.21 11694-11695 — GRB[2] 1->0 clears GR0[7:4], GR1[7:4]; a GR09 write does not */
{SP_GR, 8, 0x02, 0, 0x0FUL, 0, 0, 0, "GR2", 6935},                      /* §4.52 6941-6946 — b7-4 Reserved */
{SP_GR, 8, 0x03, 0, 0x1FUL, 0, 0, 0, "GR3", 6969},                      /* §4.53 6975-6981 — b7-5 Reserved */
{SP_GR, 8, 0x04, 0, 0x03UL, 0, 0, 0, "GR4", 7020},                      /* §4.54 7026-7029 — b7-2 Reserved */
{SP_GR, 8, 0x05, 0, 0x7FUL, 0, 0, 0, "GR5", 7062},                      /* §4.55 7068-7076 b2 "Reserved" vs GRB 11690 "GR5[2] Enabled" — extension wins; b7 Reserved */
{SP_GR, 8, 0x06, 0, 0x0FUL, 0, 0, 0, "GR6", 7159},                      /* §4.56 7165-7170 — b7-4 Reserved */
{SP_GR, 8, 0x07, 0, 0x0FUL, 0, 0, 0, "GR7", 7213},                      /* §4.57 7219-7224 — b7-4 Reserved */
{SP_GR, 8, 0x08, 0, 0xFFUL, 0, 0, 0, "GR8", 7247},                      /* §4.58 7253-7261 */

/* ===== A §5 Attribute controller, RAMDAC ===== */
{SP_PORT, 8, 0x3C0, 0, 0, 0, 0, F_SILENT, "ARX", 7283},                 /* §4.59 7287 R/W, but the value a 3C0 READ returns is never stated (index readback = CR26) */
{SP_AR, 8, 0x00, 0, 0x3FUL, 0, 0, 0, "AR0", 7327},                      /* §4.60 7333-7340 — b7-6 Reserved */
{SP_AR, 8, 0x01, 0, 0x3FUL, 0, 0, 0, "AR1", 7327},
{SP_AR, 8, 0x02, 0, 0x3FUL, 0, 0, 0, "AR2", 7327},
{SP_AR, 8, 0x03, 0, 0x3FUL, 0, 0, 0, "AR3", 7327},
{SP_AR, 8, 0x04, 0, 0x3FUL, 0, 0, 0, "AR4", 7327},
{SP_AR, 8, 0x05, 0, 0x3FUL, 0, 0, 0, "AR5", 7327},
{SP_AR, 8, 0x06, 0, 0x3FUL, 0, 0, 0, "AR6", 7327},
{SP_AR, 8, 0x07, 0, 0x3FUL, 0, 0, 0, "AR7", 7327},
{SP_AR, 8, 0x08, 0, 0x3FUL, 0, 0, 0, "AR8", 7327},
{SP_AR, 8, 0x09, 0, 0x3FUL, 0, 0, 0, "AR9", 7327},
{SP_AR, 8, 0x0A, 0, 0x3FUL, 0, 0, 0, "ARA", 7327},
{SP_AR, 8, 0x0B, 0, 0x3FUL, 0, 0, 0, "ARB", 7327},
{SP_AR, 8, 0x0C, 0, 0x3FUL, 0, 0, 0, "ARC", 7327},
{SP_AR, 8, 0x0D, 0, 0x3FUL, 0, 0, 0, "ARD", 7327},
{SP_AR, 8, 0x0E, 0, 0x3FUL, 0, 0, 0, "ARE", 7327},
{SP_AR, 8, 0x0F, 0, 0x3FUL, 0, 0, 0, "ARF", 7327},
{SP_AR, 8, 0x10, 0, 0xEFUL, 0, 0, 0, "AR10", 7362},                     /* §4.61 7368-7376 — b4 Reserved */
{SP_AR, 8, 0x11, 0, 0x3FUL, 0, 0, 0, "AR11", 7459},                     /* §4.62 7465-7472 — b7-6 Reserved */
{SP_AR, 8, 0x12, 0, 0x3FUL, 0, 0, 0, "AR12", 7496},                     /* §4.63 7502-7509 — b7-6 Reserved */
{SP_AR, 8, 0x13, 0, 0x0FUL, 0, 0, 0, "AR13", 7549},                     /* §4.64 7555-7560 — b7-4 Reserved */
{SP_AR, 8, 0x14, 0, 0x0FUL, 0, 0, 0, "AR14", 7604},                     /* §4.65 7610-7615 — b7-4 Reserved */
{SP_PORT, 8, 0x3C6, 0, 0xFFUL, 0, 0, 0, "PMASK", 4883},                 /* §4.9 4887-4897 */
{SP_PORT, 8, 0x3C7, 0, 0, 0, 0, F_WO, "DACRX", 4918},                   /* §4.10 4922 "Write only" (a read is DAC State) */
{SP_PORT, 8, 0x3C7, 0, 0, 0, 0, F_NOWRITE, "DACST", 4952},              /* §4.11 4956-4973 — b1-0 state (judged in DAC row), b7-2 Reserved */
{SP_PORT, 8, 0x3C8, 0, 0, 0, 0, F_SILENT, "DACWX", 4984},               /* §4.12 4988 "Write only" — read value unstated */
{SP_SPEC, 32, X_DAC, 0x3C9, SP_PORT, 0, 0, 0, "DAC", 5019},              /* §4.13 5034-5049 + 4970-4973 — LUT entry FFh, 3 x 6-bit (13409-13411 vs 5026-5033 8-bit: b5-0 only) */
{SP_SPEC, 8, X_HDR, 0x3C6, SP_PORT, 0, 0, 0, "HDR", 12630},             /* §8.37 12645-12649, §9.2.9 13298-13306 — R/W, all bits defined (reset 0) */

/* ===== A §6-§8 Extended sequencer SR6-SR1F ===== */
{SP_SPEC, 8, X_SR6, 0x06, SP_SR, 0, 0, 0, "SR6", 10597},               /* §8.1 10612-10618 (table 10602-10609 "Don't Care" columns contradict "any other value": only values both agree on) */
{SP_SR, 8, 0x07, 0, 0xFFUL, 0, 0, 0, "SR7", 10629},                     /* §8.2 10633-10714 */
{SP_SR, 8, 0x08, 0, 0x43UL, 0, 0, 0, "SR8", 10725},                     /* §8.3 10729-10812 — b6, b1, b0 (both configurations); b7/b2 pin readback; b5-3 meaning switches with b6 */
{SP_SR, 8, 0x09, 0, 0xFFUL, 0, 0, 0, "SR9", 10815},                     /* §8.4 10819-10837 — BIOS scratch (restored) */
{SP_SR, 8, 0x0A, 0, 0xFFUL, 0, 0, 0, "SRA", 10815},                     /* §8.4 */
{SP_SR, 8, 0x0B, 0, 0x7FUL, 0, 0, F_VCLK, "SRB", 10848},                /* §8.5 10852-10860 — b7 Reserved */
{SP_SR, 8, 0x0C, 0, 0x7FUL, 0, 0, F_VCLK, "SRC", 10848},
{SP_SR, 8, 0x0D, 0, 0x7FUL, 0, 0, F_VCLK, "SRD", 10848},
{SP_SR, 8, 0x0E, 0, 0x7FUL, 0, 0, F_VCLK, "SRE", 10848},
{SP_SR, 8, 0x0F, 0, 0x40UL, 0x04UL, 0, RWR, "SRF", 10894},              /* §8.6 10898-10965 — b6; b2 read-only (CF[9], 10904/10956); b7, b4-3 bank/bus width left out (safety); b5, b1-0 Reserved */
{SP_SR, 8, 0x10, 0, 0xFFUL, 0, 0, 0, "SR10", 10980},                    /* §8.7 10984-11008 */
{SP_SPEC, 8, X_SR10L, 0x10, SP_SR, 0, 0, 0, "SR10L", 10980},           /* §8.7 11001-11002 — stored low 3 bits via 3C4: where in the byte is not stated */
{SP_SR, 8, 0x11, 0, 0xFFUL, 0, 0, 0, "SR11", 11019},                    /* §8.8 11023-11047 */
{SP_SR, 8, 0x12, 0, 0x87UL, 0, 0, 0, "SR12", 11058},                    /* §8.9 11062-11096 — b6-3 Reserved */
{SP_SR, 8, 0x13, 0, 0x3FUL, 0, 0, 0, "SR13", 11107},                    /* §8.10 11111-11136 — b7-6 Reserved */
{SP_SR, 8, 0x14, 0, 0xFFUL, 0, 0, 0, "SR14", 11147},                    /* §8.11 11151-11168 "R/W Data" */
{SP_SR, 8, 0x15, 0, 0xFFUL, 0, 0, 0, "SR15", 11147},                    /* §8.11 */
{SP_SR, 8, 0x16, 0, 0x0FUL, 0, 0, 0, "SR16", 11179},                    /* §8.12 11183-11204 — b7-4 Reserved */
{SP_SR, 8, 0x17, 0, 0x44UL, 0, 0, 0, "SR17", 11215},                    /* §8.13 11219-11259 — b6, b2; b7/b1 DRAM bank config left out (safety); b3 Rev B only; b5-4, b0 Reserved */
{SP_SR, 8, 0x18, 0, 0xDEUL, 0, 0, 0, "SR18", 11270},                    /* §8.14 11274-11351 — b0 SG start/status (self-clearing); b5 data generator left out (safety: drives memory bus) */
{SP_SR, 8, 0x19, 0, 0, 0, 0, F_SILENT, "SR19", 11354},                  /* §8.15 11358-11377 — b7-0 "Result" and b1-0 "Byte Select" name the same bits */
{SP_SR, 8, 0x1A, 0, 0, 0, 0, F_NOWRITE, "SR1A", 11388},                 /* §8.16 11392-11409 — SG result, runtime */
{SP_SR, 8, 0x1B, 0, 0xFFUL, 0, 0, F_VCLK, "SR1B", 11420},               /* §8.17 11424-11444 — b7-1 D, b0 P */
{SP_SR, 8, 0x1C, 0, 0xFFUL, 0, 0, F_VCLK, "SR1C", 11420},
{SP_SR, 8, 0x1D, 0, 0xFFUL, 0, 0, F_VCLK, "SR1D", 11420},
{SP_SR, 8, 0x1E, 0, 0xFFUL, 0, 0, F_VCLK, "SR1E", 11420},
{SP_SR, 8, 0x1F, 0, 0x7FUL, 0, 0, F_NOWRITE, "SR1F", 11455},            /* §8.18 11459-11495 — MCLK / MCLK-as-VCLK: "never programmed by an application" */

/* ===== A §9/§12 Extended GR ===== */
{SP_GR, 8, 0x09, 0, 0xFFUL, 0, 0, 0, "GR9", 11509},                     /* §8.19 11513-11553 */
{SP_GR, 8, 0x0A, 0, 0xFFUL, 0, 0, 0, "GRA", 11592},                     /* §8.20 11596-11618 */
{SP_GR, 8, 0x0B, 0, 0x3DUL, 0, 0, 0, "GRB", 11629},                     /* §8.21 11633-11706 — b1 in its own row: b1 and b4 "must not be selected simultaneously" (11700-11701); b7-6 Reserved */
{SP_GR, 8, 0x0B, 0, 0x02UL, 0, 0, 0, "GRB1", 11629},                    /* §8.21 11698-11701 — b1 alone (b4 kept as found) */
{SP_GR, 8, 0x0C, 0, 0xFFUL, 0, 0, 0, "GRC", 11717},                     /* §8.22 11721-11751 */
{SP_GR, 8, 0x0D, 0, 0xFFUL, 0, 0, 0, "GRD", 11762},                     /* §8.23 11766-11785 */
{SP_GR, 8, 0x0E, 0, 0x27UL, 0, 0, 0, "GRE", 11796},                     /* §8.24 11800-11874 — b5, b2, b1, b0; b4/b3 power-down/static clock left out (safety: procedure 11825-11838); b7-6 Reserved */
{SP_GR, 8, 0x10, 0, 0xFFUL, 0, 0, 0, "GR10", 7726},                     /* §5.1 7731-7773 */
{SP_GR, 8, 0x11, 0, 0xFFUL, 0, 0, 0, "GR11", 7726},
{SP_GR, 8, 0x12, 0, 0xFFUL, 0, 0, 0, "GR12", 7726},
{SP_GR, 8, 0x13, 0, 0xFFUL, 0, 0, 0, "GR13", 7726},
{SP_GR, 8, 0x14, 0, 0xFFUL, 0, 0, 0, "GR14", 7726},
{SP_GR, 8, 0x15, 0, 0xFFUL, 0, 0, 0, "GR15", 7726},
{SP_GR, 8, 0x16, 0, 0, 0, 0, F_NOWRITE, "GR16", 11885},                 /* §8.25 11900 read only, live counter (judged in LINE) */
{SP_SPEC, 16, X_LINE, 0x16, SP_GR, 0, 0, 0, "LINE", 11885},            /* §8.25 11903-11918, §8.26 11976-11977 — 10-bit vertical line counter, GR17 then GR16 */
{SP_GR, 8, 0x17, 0, 0x68UL, 0, 0, 0, "GR17", 11929},                    /* §8.26 11933-11977 — b6-5, b3; b2 INTR# enable left out (safety); b4 RO V-Port status, b1-0 live; b7 Reserved */
{SP_GR, 8, 0x18, 0, 0x08UL, 0, 0, 0, "GR18", 11988},                    /* §8.27 11994-12076 — b3 only; b6-5 need PCI30[0]=0 (12011-12019), b4 tri-states DRAM, b2-0 DRAM timing (safety); b7 Reserved */
{SP_GR, 8, 0x19, 0, 0x3FUL, 0, 0, 0, "GR19", 12087},                    /* §8.28 12091-12130 — GPIO off (CF3=1); b7-6 Reserved */
{SP_GR, 8, 0x1A, 0, 0xFFUL, 0, 0, 0, "GR1A", 12141},                    /* §8.29 12145-12163 "R/W Data" (BIOS scratch, restored) */
{SP_GR, 8, 0x1B, 0, 0xFFUL, 0, 0, 0, "GR1B", 12141},
{SP_GR, 8, 0x1C, 0, 0xFFUL, 0, 0, 0, "GR1C", 9905},                     /* §6.28 9909-9917 chroma key */
{SP_GR, 8, 0x1D, 0, 0xFFUL, 0, 0, 0, "GR1D", 9905},
{SP_GR, 8, 0x1E, 0, 0xFFUL, 0, 0, 0, "GR1E", 9905},
{SP_GR, 8, 0x1F, 0, 0xFFUL, 0, 0, 0, "GR1F", 9905},

/* ===== B §2-§6 BitBLT registers through 3CF (12961: I/O reads allowed) ===== */
{SP_GR, 8, 0x20, 0, 0xFFUL, 0, 0, 0, "GR20", 7787},                     /* §5.2 7792-7809 */
{SP_GR, 8, 0x21, 0, 0x1FUL, 0, 0, 0, "GR21", 7787},                     /* §5.2 7809 "bits 12:8 in GR21" — b7-5 not listed */
{SP_GR, 8, 0x22, 0, 0xFFUL, 0, 0, 0, "GR22", 7820},                     /* §5.3 7825-7842 */
{SP_GR, 8, 0x23, 0, 0x07UL, 0, 0, 0, "GR23", 7820},                     /* §5.3 7841-7842 "bits 10:8 in GR23" */
{SP_GR, 8, 0x24, 0, 0xFFUL, 0, 0, 0, "GR24", 7853},                     /* §5.4 7858-7875 */
{SP_GR, 8, 0x25, 0, 0x1FUL, 0, 0, 0, "GR25", 7853},                     /* §5.4 7874 bits 12:8 */
{SP_GR, 8, 0x26, 0, 0xFFUL, 0, 0, 0, "GR26", 7886},                     /* §5.5 7891-7908 */
{SP_GR, 8, 0x27, 0, 0x1FUL, 0, 0, 0, "GR27", 7886},                     /* §5.5 bits 12:8 */
{SP_GR, 8, 0x28, 0, 0xFFUL, 0, 0, 0, "GR28", 7919},                     /* §5.6 7924-7941 */
{SP_GR, 8, 0x29, 0, 0xFFUL, 0, 0, 0, "GR29", 7919},
{SP_GR, 8, 0x2A, 0, 0x3FUL, 0, 0, 0, "GR2A", 7919},                     /* §5.6 7940 bits 21:16 (I/O write does not autostart: 13909-13910) */
{SP_GR, 8, 0x2C, 0, 0xFFUL, 0, 0, 0, "GR2C", 7952},                     /* §5.7 7957-7976 */
{SP_GR, 8, 0x2D, 0, 0xFFUL, 0, 0, 0, "GR2D", 7952},
{SP_GR, 8, 0x2E, 0, 0x3FUL, 0, 0, 0, "GR2E", 7952},                     /* §5.7 bits 21:16 */
{SP_GR, 8, 0x2F, 0, 0x7FUL, 0, 0, 0, "GR2F", 7987},                     /* §5.8 7992-8027 — b7 Reserved */
{SP_GR, 8, 0x30, 0, 0xFDUL, 0, 0, 0, "GR30", 8038},                     /* §5.9 8043-8142 — b1 Reserved "must be 0" (8136) */
{SP_GR, 8, 0x31, 0, 0xE6UL, 0, 0, F_NOWRITE, "GR31", 8153},             /* §5.10 8158-8231 — START/RESET/autostart: never written; b4/b0 read-only status */
{SP_GR, 8, 0x32, 0, 0xFFUL, 0, 0, 0, "GR32", 8242},                     /* §5.11 8247-8258 */
{SP_GR, 8, 0x33, 0, 0, 0, 0, F_SILENT, "GR33", 8365},                   /* §5.12 8379-8380 "GR31[7] and CR5E[5]" vs §8.24 11816-11819 "GRE[5] or GR31[7]" vs 8175: when GR33 is WRITABLE is contradictory */
{SP_SPEC, 8, X_GR33WP, 0x33, SP_GR, 0, 0, 0, "GR33WP", 8365},          /* all three agree: GRE[5]=0 and GR31[7]=0 -> write discarded (11817-11819) */
{SP_GR, 8, 0x34, 0, 0xFFUL, 0, 0, 0, "GR34", 8424},                     /* §5.13 8429-8451 */
{SP_GR, 8, 0x35, 0, 0xFFUL, 0, 0, 0, "GR35", 8424},

/* ===== A §10 Extended CRTC ===== */
{SP_CR, 8, 0x19, 0, 0xFFUL, 0, 0, 0, "CR19", 12174},                    /* §8.30 12178-12196 */
{SP_CR, 8, 0x1A, 0, 0xFFUL, 0, 0, 0, "CR1A", 12209},                    /* §8.31 12213-12279 */
{SP_CR, 8, 0x1B, 0, 0xFFUL, 0, 0, 0, "CR1B", 12292},                    /* §8.32 12296-12370 */
{SP_CR, 8, 0x1C, 0, 0xFFUL, 0, 0, 0, "CR1C", 12383},                    /* §8.33 12387-12459 */
{SP_CR, 8, 0x1D, 0, 0xFEUL, 0, 0, 0, "CR1D", 12472},                    /* §8.34 12476-12541 — b0 Reserved */
{SP_CR, 8, 0x25, 0, 0, 0xFFUL, 0, RWR, "CR25", 12554},                  /* §8.35 12569 "read-only"; value is factory data (reset b7=0 b6=1 only) */
{SP_CR, 8, 0x27, 0, 0, 0xFCUL, 0xB8UL, F_ROWR, "CR27", 12588},          /* §8.36 12592-12613 — read only, Device ID [5:0] = 101110 (b7-2 = B8h); b1-0 Reserved */

/* ===== C Video window / capture (CR31-CR3F, CR50-CR5E) ===== */
{SP_CR, 8, 0x31, 0, 0xFFUL, 0, 0, 0, "CR31", 8564},                     /* §6.1 8568-8576 */
{SP_CR, 8, 0x32, 0, 0xFFUL, 0, 0, 0, "CR32", 8608},                     /* §6.2 8612-8620 (b1 mislabelled "[0]") */
{SP_CR, 8, 0x33, 0, 0xFFUL, 0, 0, 0, "CR33", 8655},                     /* §6.3 */
{SP_CR, 8, 0x34, 0, 0xFFUL, 0, 0, 0, "CR34", 8705},                     /* §6.4 */
{SP_CR, 8, 0x35, 0, 0xFFUL, 0, 0, 0, "CR35", 8754},                     /* §6.5 */
{SP_CR, 8, 0x36, 0, 0x3FUL, 0, 0, 0, "CR36", 8794},                     /* §6.6 8798-8805 — b7-6 Reserved */
{SP_CR, 8, 0x37, 0, 0xFFUL, 0, 0, 0, "CR37", 8832},                     /* §6.7 */
{SP_CR, 8, 0x38, 0, 0xFFUL, 0, 0, 0, "CR38", 8863},                     /* §6.8 8867-8875 (every bit mislabelled "WVE [7]") */
{SP_CR, 8, 0x39, 0, 0x0FUL, 0, 0, 0, "CR39", 8895},                     /* §6.9 8899-8904 — b7-4 Reserved */
{SP_CR, 8, 0x3A, 0, 0xFFUL, 0, 0, 0, "CR3A", 8928},                     /* §6.10 */
{SP_CR, 8, 0x3B, 0, 0xFFUL, 0, 0, 0, "CR3B", 8928},
{SP_CR, 8, 0x3C, 0, 0x2FUL, 0, 0, 0, "CR3C", 8976},                     /* §6.11 8980-8987 — b7-6, b4 Reserved */
{SP_CR, 8, 0x3D, 0, 0xFFUL, 0, 0, 0, "CR3D", 9015},                     /* §6.12 */
{SP_CR, 8, 0x3E, 0, 0xBEUL, 0, 0, 0, "CR3E", 9059},                     /* §6.13 9063-9071 — b0 master enable left out (safety: window with test geometry); b6 Reserved */
{SP_CR, 8, 0x3F, 0, 0x31UL, 0, 0, 0, "CR3F", 9144},                     /* §6.14 9148-9203 — b7/b6/b2 read-only live; b3 "must be 0" (9182); b1 V-Port IRQ enable left out (safety) */
{SP_CR, 8, 0x50, 0, 0xFCUL, 0, 0, 0, "CR50", 9227},                     /* §6.15 9231-9300 — b1-0 pin configuration left out (safety: turns the pixel bus into a capture port; 01 Reserved) */
{SP_CR, 8, 0x51, 0, 0x07UL, 0, 0, 0, "CR51", 9315},                     /* §6.16 9319-9324 — b3 capture enable left out (safety: capture writes VRAM); b7-4 Reserved */
{SP_CR, 8, 0x52, 0, 0x07UL, 0, 0, 0, "CR52", 9370},                     /* §6.17 — b7-3 Reserved */
{SP_CR, 8, 0x53, 0, 0x07UL, 0, 0, 0, "CR53", 9420},                     /* §6.18 — b7-3 Reserved */
{SP_CR, 8, 0x54, 0, 0x1FUL, 0, 0, 0, "CR54", 9470},                     /* §6.19 — b7-5 Reserved */
{SP_CR, 8, 0x56, 0, 0x1FUL, 0, 0, 0, "CR56", 9502},                     /* §6.20 — b7-5 Reserved */
{SP_CR, 8, 0x57, 0, 0xFFUL, 0, 0, 0, "CR57", 9553},                     /* §6.21 */
{SP_CR, 8, 0x58, 0, 0x6FUL, 0, 0, 0, "CR58", 9589},                     /* §6.22 9593-9601 — b7, b4 Reserved */
{SP_CR, 8, 0x59, 0, 0xFFUL, 0, 0, 0, "CR59", 9632},                     /* §6.23 (b6 mislabelled "[9]") */
{SP_CR, 8, 0x5A, 0, 0xFFUL, 0, 0, 0, "CR5A", 9632},
{SP_CR, 8, 0x5B, 0, 0x1FUL, 0, 0, 0, "CR5B", 9679},                     /* §6.24 — b7-5 Reserved */
{SP_CR, 8, 0x5C, 0, 0xFFUL, 0, 0, 0, "CR5C", 9714},                     /* §6.25 */
{SP_CR, 8, 0x5D, 0, 0x3FUL, 0, 0, 0, "CR5D", 9773},                     /* §6.26 — b7-6 Reserved */
{SP_CR, 8, 0x5E, 0, 0x37UL, 0, 0, 0, "CR5E", 9816},                     /* §6.27 9820-9904 — b7-6, b3 Reserved (patterns never hit the 110 code) */

/* ===== A §13 PCI configuration (Rev A, CF3=1) ===== */
{SP_PCI, 32, 0x00, 0, 0, 0xFFFFFFFFUL, 0x00B81013UL, F_ROWR|F_CLI, "PCI00", 10003}, /* §7.1 10045-10049, table 9-5 13112-13114 — 00B8h / 1013h, read only */
{SP_PCI, 16, 0x04, 0, 0x0023UL, 0, 0, F_CLI, "PCI04", 10060},          /* §7.2 10086-10101 — b5, b1, b0; b15-6, b4-2 "must be programmed to 0" (not judged) */
{SP_PCI, 16, 0x06, 0, 0, 0x0600UL, 0x0200UL, F_ROWR|F_CLI, "PCI06", 10060}, /* §7.2 10082-10083 — DEVSEL "always returns 01" (b26-25); rest Reserved */
{SP_PCI, 32, 0x08, 0, 0, 0xFFFFFF00UL, 0x03000000UL, F_ROWR|F_CLI, "PCI08", 10112}, /* §7.3 10154-10160 — class 030000, revision "X" */
{SP_PCI, 32, 0x0C, 0, 0, 0xFFFFFFFFUL, 0, F_ROWR|F_CLI, "PCI0C", 13103}, /* table 9-5 13122 — Reserved, read only, 0 */
{SP_SPEC, 32, X_BAR0, 0x10, SP_PCI, 0, 0, 0, "PCI10", 10169},          /* §7.4 10183-10204 — Rev A b31-24 base (16 MB), b23-1 "always returns 0", b0 = 0 */
{SP_PCI, 32, 0x14, 0, 0, 0xFFFFFFFFUL, 0, F_ROWR|F_CLI, "PCI14", 10215}, /* §7.5 10228-10241 — CF3=1: "All 0s", VGA I/O and GPIO disabled */
{SP_PCI, 32, 0x18, 0, 0, 0xFFFFFFFFUL, 0, F_ROWR|F_CLI, "PCI18", 13103}, /* table 9-5 13132 — 18-2B Reserved, read only, 0 (PCI18 GPIO is Rev B) */
{SP_PCI, 32, 0x1C, 0, 0, 0xFFFFFFFFUL, 0, F_ROWR|F_CLI, "PCI1C", 13103},
{SP_PCI, 32, 0x20, 0, 0, 0xFFFFFFFFUL, 0, F_ROWR|F_CLI, "PCI20", 13103},
{SP_PCI, 32, 0x24, 0, 0, 0xFFFFFFFFUL, 0, F_ROWR|F_CLI, "PCI24", 13103},
{SP_PCI, 32, 0x28, 0, 0, 0xFFFFFFFFUL, 0, F_ROWR|F_CLI, "PCI28", 13103},
{SP_PCI, 32, 0x2C, 0, 0, 0xFFFFFFFFUL, 0, F_ROWR|F_CLI, "PCI2C", 13103}, /* table 9-5 13134 — 2C-2F Reserved (Revision A), read only, 0 */
{SP_SPEC, 32, X_ROM, 0x30, SP_PCI, 0, 0, 0, "PCI30", 10390},           /* §7.9 10395-10413 — base "31:14" vs "32-Kbyte" (10405, 13295): both make b31-15 writable; b14 not judged */
{SP_PCI, 32, 0x34, 0, 0, 0xFFFFFFFFUL, 0, F_ROWR|F_CLI, "PCI34", 13103}, /* table 9-5 13140 — 34-3B Reserved, read only, 0 */
{SP_PCI, 32, 0x38, 0, 0, 0xFFFFFFFFUL, 0, F_ROWR|F_CLI, "PCI38", 13103},
{SP_PCI, 16, 0x3C, 0, 0x00FFUL, 0xFF00UL, 0, RWR|F_CLI, "PCI3C", 10424}, /* §7.10 10446-10457 — b7-0 line R/W; b15-8 pin read only (01/00 by CF14 strap) */
{SP_PCI, 16, 0x3E, 0, 0, 0, 0, F_SILENT, "PCI3E", 10424},              /* not in §7 or table 9-5 (3C is the last register, 16 bits) */
};
#define CL46RB_N (sizeof(cl46rb_tab)/sizeof(cl46rb_tab[0]))

#undef RWR
#endif /* CL46RB_TAB_H */
