/*
 * tools/tests/device/sioport.c
 *
 * W83877F Super I/O — configuration window and port RELOCATION.
 * docs/device/DESIGN-SERIAL-LPT.md §3.2, M3.
 *
 * ★THIS IS THE TEST FOR LAYER 2.  comport/lptport prove a port decodes at an
 * address; this proves the address is a decision some chip makes and can
 * change.  The two halves that matter are easy to get half-right:
 *   - the new address answers, AND
 *   - the OLD address stops answering.
 * A model that adds a decode without removing the previous one passes the
 * first and fails the second, and the guest only finds out later when two
 * devices answer the same port.
 *
 * ★SINGLE AXIS, deliberately.  86Box implements no port-0xE9 debug channel, so
 * a .COM's log cannot be compared against it, and Bochs has no super I/O at
 * all.  The cross-axis question for this chip is answered by the POST I/O
 * stream diff and the POST summary screen instead (DESIGN-SERIAL-LPT §3.2③④);
 * this file is the contract test that says the relocation machinery works.
 *
 * Runs on the instrument machine only — the product machine has no such chip
 * (machine.c has_w83877_superio), so the ini pins `machine = p65up5`.
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[SIOPORT] "

#define CFG_IDX 0x03F0
#define CFG_DAT 0x03F1
#define KEY     0x87

/* Configuration registers used here. */
#define CR00    0x00    /* bit3 = LPT ECP, bit2 = LPT EPP */
#define CR04    0x04    /* power-down: bit5 = UART1, bit4 = UART2, bit7 = LPT */
#define CR09    0x09    /* bit6 = read-only latch, bit7 = LPT extended modes */
#define CR24    0x24    /* COM1 base >> 2 */
#define CR25    0x25    /* COM2 base >> 2 */
#define CR28    0x28    /* UART IRQ selectors */

#define COM1_SCR (0x03F8 + 7)
#define COM3_SCR (0x03E8 + 7)

#define LPT_BASE 0x0378
#define LPT_ECR   (LPT_BASE + 0x402)    /* 0x77A */
#define LPT_CNFGA (LPT_BASE + 0x400)    /* 0x778 — configuration mode only */
#define LPT_CNFGB (LPT_BASE + 0x401)    /* 0x779 —      "          "       */
#define LPT_STAT (LPT_BASE + 1)

static int g_pass = 0;
static int g_fail = 0;

static void chk(const char *what, unsigned int got, unsigned int want)
{
    int ok = (got == want);
    log_str(TAG); log_str(what);
    log_str(" got="); log_hex16(got);
    log_str(" want="); log_hex16(want);
    log_str(" "); log_pass(ok); log_nl();
    if (ok) g_pass++; else g_fail++;
}

static void note(const char *what, unsigned int v)
{
    log_str(TAG); log_str(what); log_str("="); log_hex16(v); log_nl();
}

/* Open the configuration window.
 *
 * ★The key must arrive TWICE IN A ROW on this variant.  Writing 0xAA first is
 * not superstition: it forces a known state whatever the BIOS left behind —
 * if the window is open it closes it, and if it is shut the write is discarded
 * and only resets the repeat counter. */
static void sio_unlock(void)
{
    out_byte(CFG_IDX, 0xAA);
    out_byte(CFG_IDX, KEY);
    out_byte(CFG_IDX, KEY);
}

static void sio_lock(void)
{
    out_byte(CFG_IDX, 0xAA);
}

static unsigned char sio_read(unsigned char reg)
{
    out_byte(CFG_IDX, reg);
    return in_byte(CFG_DAT);
}

static void sio_write(unsigned char reg, unsigned char val)
{
    out_byte(CFG_IDX, reg);
    out_byte(CFG_DAT, val);
}

/* Does a UART answer at this scratch-register address?
 *
 * ★The scratch register is the right probe: it is pure storage with no side
 * effects, so a port that is really there round-trips any byte, and a port
 * that is not reads back the bus's idle 0xFF.  Probing with two DIFFERENT
 * values matters — 0xFF alone cannot tell a live port from a dead one. */
static int port_alive(unsigned int scr)
{
    out_byte(scr, 0x5A);
    if (in_byte(scr) != 0x5A) return 0;
    out_byte(scr, 0xA5);
    if (in_byte(scr) != 0xA5) return 0;
    return 1;
}

int main(void)
{
    unsigned char cr09, cr24, cr25, cr28;
    unsigned int  i;

    log_str(TAG "begin"); log_nl();

    /* --- the window is shut until the key opens it --- */
    sio_lock();
    chk("locked.idx", in_byte(CFG_IDX), 0x00FF);
    chk("locked.dat", in_byte(CFG_DAT), 0x00FF);

    sio_unlock();

    /* The index register reads back what was last selected — the cheapest
     * proof the window is open at all. */
    out_byte(CFG_IDX, CR24);
    chk("unlocked.idx", in_byte(CFG_IDX), CR24);

    cr09 = sio_read(CR09);
    cr24 = sio_read(CR24);
    cr25 = sio_read(CR25);
    cr28 = sio_read(CR28);
    note("cr09", cr09);
    note("cr24", cr24);
    note("cr25", cr25);
    note("cr28", cr28);

    /* Power-on map for this board: COM1 0x3F8, COM2 0x2F8, IRQ4/IRQ3.
     * These are read from the CHIP, not assumed — if the BIOS reprogrammed
     * them the note lines above say so and these two fail loudly. */
    chk("map.com1", cr24, 0x00FE);      /* 0xFE << 2 = 0x3F8 */
    chk("map.com2", cr25, 0x00BE);      /* 0xBE << 2 = 0x2F8 */
    chk("map.irqs", cr28, 0x0043);      /* sel 4 -> IRQ4, sel 3 -> IRQ3 */

    if (cr09 & 0x40) {
        /* CR09 bit 6 latches the register file read-only until a reset, so a
         * BIOS that sets it makes everything below impossible.  Say so rather
         * than reporting a string of failures that all mean the same thing. */
        log_str(TAG "SKIP relocation — CR09 bit6 (rw_locked) is set by firmware");
        log_nl();
        goto done;
    }

    /* --- baseline --- */
    chk("base.com1.alive", (unsigned int)port_alive(COM1_SCR), 1);
    chk("base.com3.dead",  (unsigned int)port_alive(COM3_SCR), 0);

    /* --- relocate COM1 to 0x3E8 --- */
    sio_write(CR24, 0xFA);              /* 0xFA << 2 = 0x3E8 */
    chk("move.new.alive", (unsigned int)port_alive(COM3_SCR), 1);
    /* ★The half that catches a missing io_removehandler. */
    chk("move.old.dead",  (unsigned int)port_alive(COM1_SCR), 0);

    /* --- power the port down: neither address may answer --- */
    sio_write(CR04, (unsigned char)(sio_read(CR04) | 0x20));
    chk("off.new.dead", (unsigned int)port_alive(COM3_SCR), 0);
    chk("off.old.dead", (unsigned int)port_alive(COM1_SCR), 0);

    /* --- and back --- */
    sio_write(CR04, (unsigned char)(sio_read(CR04) & 0xDF));
    chk("on.again.alive", (unsigned int)port_alive(COM3_SCR), 1);

    sio_write(CR24, 0xFE);              /* home */
    chk("home.alive", (unsigned int)port_alive(COM1_SCR), 1);
    chk("home.old.dead", (unsigned int)port_alive(COM3_SCR), 0);

    /* --- an all-zero base register is also "off" --- */
    sio_write(CR24, 0x00);
    chk("zerobase.dead", (unsigned int)port_alive(COM1_SCR), 0);
    sio_write(CR24, 0xFE);
    chk("zerobase.restored", (unsigned int)port_alive(COM1_SCR), 1);

    /* ================================================================
     * ECP — the mode Win95 has to see before it will call this an ECP
     * printer port (*PNP0401), and the reason the chip matters for the
     * parallel side at all.
     *
     * ★The whole chain is under test here: a CHIP register turns the mode
     * on, and a PORT three addresses higher up starts decoding because of
     * it.  Testing the ECR alone would pass on a port that decodes 0x77A
     * unconditionally — which is a port every guest would detect as ECP
     * even with ECP switched off.
     * ================================================================ */

    /* ★DO NOT ASSUME THE POWER-ON STATE.  The first version of this asserted
     * that the ECP window was absent before the test enabled it, and failed:
     * the period Award BIOS configures this port as ECP+EPP during POST, so by
     * the time a .COM runs the mode is already on and the status register's low
     * bits already read 0x06 (EPP) rather than the SPP open bus.  That is the
     * machine being configured, not the port being wrong.
     *
     * So the test ESTABLISHES the state it wants and checks the transitions in
     * both directions, and records what firmware actually left. */
    note("cr00.asfound", sio_read(CR00));
    note("cr09.asfound", sio_read(CR09));
    note("ecr.asfound", in_byte(LPT_ECR));
    note("stat.asfound", in_byte(LPT_STAT));

    /* --- all extended modes off: the second window must GO --- */
    sio_write(CR00, (unsigned char)(sio_read(CR00) & 0xF3));   /* clear ECP+EPP */
    chk("ecp.off.window", in_byte(LPT_ECR), 0x00FF);
    chk("ecp.off.stat", (unsigned int)(in_byte(LPT_STAT) & 0x07), 0x0007);

    /* --- ECP alone --- */
    sio_write(CR09, (unsigned char)(sio_read(CR09) | 0x80));
    sio_write(CR00, (unsigned char)(sio_read(CR00) | 0x08));

    /* ★Bits 1..0 report the FIFO, they are not storage: with nothing attached
     * the FIFO is empty forever, so every mode reads back with bit0 set.  A
     * register that simply remembered the byte would return 0x34 here. */
    out_byte(LPT_ECR, 0x34);
    chk("ecp.ecr.mode1", in_byte(LPT_ECR), 0x0035);
    out_byte(LPT_ECR, 0x14);
    chk("ecp.ecr.mode0", in_byte(LPT_ECR), 0x0015);
    out_byte(LPT_ECR, 0x74);
    chk("ecp.ecr.mode3", in_byte(LPT_ECR), 0x0075);

    /* --- configuration mode (ECR 111): CNFGA / CNFGB -------------------
     *
     * ★This is the pair a period OS uses to CONFIRM an ECP port, and it is
     * what separates "an ECR-shaped register" from an ECP port.  Measured
     * 2026-08-16: Win95 Setup's DETECTLPT writes ECR=0xF4 and reads these two;
     * while we answered open bus it filed the port as a plain *PNP0400
     * printer port even though every other ECP check passed.  The reference
     * answers 0x10 (impID=1, 8-bit FIFO) and 0x00.
     *
     * The negative half matters as much: OUTSIDE configuration mode those two
     * addresses are the FIFO data port, which we do not implement — so they
     * must read as open bus, not as CNFGA.  A port that answered 0x10 in every
     * mode would tell a driver its FIFO is full of 0x10 bytes. */
    out_byte(LPT_ECR, 0xF4);                        /* mode 111 = config */
    chk("ecp.cnfga", in_byte(LPT_CNFGA), 0x0010);
    chk("ecp.cnfgb", in_byte(LPT_CNFGB), 0x0000);
    out_byte(LPT_ECR, 0x34);                        /* mode 001 = PS/2 */
    chk("ecp.cnfga.gated", in_byte(LPT_CNFGA), 0x00FF);
    chk("ecp.cnfgb.gated", in_byte(LPT_CNFGB), 0x00FF);

    /* --- the ECP FIFO, in the one mode that keeps bytes -----------------
     *
     * ★Mode 110 (test FIFO) is a self-test buffer: the spec says it does NOT
     * transfer, so a port with nothing attached can exercise the whole path.
     * That is precisely why a period OS uses it to confirm an ECP port —
     * measured 2026-08-16, Win95 writes one byte here and reads the ECR back
     * expecting «empty» to have cleared.  Everything below is that sequence
     * plus the two edges it does not test (full, and the reset on mode exit). */
    out_byte(LPT_ECR, 0xD4);                        /* mode 110 = test FIFO */
    chk("ecp.fifo.empty", in_byte(LPT_ECR), 0x00D5);
    out_byte(LPT_CNFGA, 0xA5);                      /* one byte in */
    chk("ecp.fifo.filled", in_byte(LPT_ECR), 0x00D4);
    chk("ecp.fifo.read", in_byte(LPT_CNFGA), 0x00A5);
    chk("ecp.fifo.drained", in_byte(LPT_ECR), 0x00D5);

    /* 16 deep — the depth CNFGA's impID=1 promises.  The 17th byte must not
     * fit; a FIFO that never reports full would let a driver overrun it. */
    for (i = 0; i < 17; i++)
        out_byte(LPT_CNFGA, (unsigned char)(0x10 + i));
    chk("ecp.fifo.full", in_byte(LPT_ECR), 0x00D6);

    /* Leaving a FIFO mode empties it. */
    out_byte(LPT_ECR, 0x34);                        /* mode 001 */
    out_byte(LPT_CNFGA, 0x5A);                      /* ★must go nowhere */
    out_byte(LPT_ECR, 0xD4);
    chk("ecp.fifo.reset", in_byte(LPT_ECR), 0x00D5);
    out_byte(LPT_ECR, 0x34);

    /* The status register's low three bits stop being open bus in ECP.  They
     * happen to read 0x07 in ECP as they do in SPP, so this alone does not
     * separate the modes — the window's presence above does.  EPP is what
     * changes them (bit 0 becomes the timeout flag), checked next. */
    note("stat.ecp", in_byte(LPT_STAT));
    chk("ecp.stat.low", (unsigned int)(in_byte(LPT_STAT) & 0x07), 0x0007);

    /* --- EPP: bit 0 of status becomes the timeout flag, and the primary
     * window widens from 4 registers to 8 --- */
    sio_write(CR00, (unsigned char)(sio_read(CR00) | 0x04));
    note("stat.epp", in_byte(LPT_STAT));
    chk("epp.stat.low", (unsigned int)(in_byte(LPT_STAT) & 0x07), 0x0006);
    sio_write(CR00, (unsigned char)(sio_read(CR00) & 0xFB));
    chk("epp.off.stat", (unsigned int)(in_byte(LPT_STAT) & 0x07), 0x0007);

    /* And the data latch still works — turning a mode on must not break SPP. */
    out_byte(LPT_BASE, 0x69);
    chk("ecp.dat", in_byte(LPT_BASE), 0x0069);

    /* Off again: the window has to GO, not merely stop being useful. */
    sio_write(CR00, (unsigned char)(sio_read(CR00) & 0xF7));
    chk("ecp.off.again", in_byte(LPT_ECR), 0x00FF);
    chk("ecp.off.dat", in_byte(LPT_BASE), 0x0069);

done:
    /* --- the window closes again --- */
    sio_lock();
    chk("relocked.idx", in_byte(CFG_IDX), 0x00FF);
    chk("relocked.dat", in_byte(CFG_DAT), 0x00FF);

    /* ★And the port survives the window closing.  Locking the configuration
     * space must not disturb what it configured. */
    chk("after.com1.alive", (unsigned int)port_alive(COM1_SCR), 1);

    log_str(TAG "end pass="); log_dec((unsigned int)g_pass);
    log_str(" fail="); log_dec((unsigned int)g_fail); log_nl();

    halt_guest();
    return 0;
}
