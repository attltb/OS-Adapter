/*
 * tools/tests/floptest.c
 *
 * OS Adapter Layer 2 scenario S47 — floppy read via BIOS INT 13h.
 *
 * Verifies the whole floppy READ path end to end from the guest: a guest INT 13h
 * AH=02 read of drive A: cylinder 0 / head 0 / sector 1 → SeaBIOS's FDC driver →
 * our fdc.c (82077 registers + DMA) → disk_read_sectors → image_disk → the
 * meta:/FLOPPY.IMG backend.  The media is a bootable 1.44M floppy, so the boot
 * sector ends in the 0x55AA signature — check it to confirm the bytes are real.
 *
 * (Booting FROM the floppy would also prove this, but the fw_cfg bootorder
 * BIOS-id→path mapping is a separate pivot gap, so drive the read directly.)
 */

#include <i86.h>
#include "test_lib.h"

/* INT 13h AH=00: reset disk system (DL = drive). */
extern void bios_disk_reset(unsigned char drive);
#pragma aux bios_disk_reset =   \
    "mov ah, 0"                 \
    "int 13h"                   \
    parm [dl] modify [ax];

/* INT 13h AH=02: read sectors.  ES:BX = buffer (DS=ES in tiny .COM), AL = count,
 * CH = cyl, CL = sector, DH = head, DL = drive.  Returns AH (status; 0 = OK). */
extern unsigned char bios_floppy_read_s0(unsigned char drive, void *buf);
#pragma aux bios_floppy_read_s0 =   \
    "push es"                       \
    "push ds"                       \
    "pop  es"                       \
    "mov ax, 0201h"                 \
    "mov cx, 0001h"                 \
    "mov dh, 0"                     \
    "int 13h"                       \
    "mov al, ah"                    \
    "pop es"                        \
    parm [dl] [bx]                  \
    value [al]                      \
    modify exact [ax cx dh es];

#define TAG "[FLOPTEST] "
static void log_tag(const char *key) { log_str(TAG); log_str(key); log_char('='); }

static unsigned char buf[512];

int main(void)
{
    unsigned char st;
    int i, sig_ok, nonzero;

    log_str(TAG); log_str("begin\n");

    for (i = 0; i < 512; i++) buf[i] = 0;

    bios_disk_reset(0x00);                    /* reset drive A: */
    st = bios_floppy_read_s0(0x00, buf);      /* read boot sector */

    log_tag("int13_read"); log_str("status="); log_hex8(st);
    log_str(" "); log_pass(st == 0); log_nl();
    if (st != 0) { log_tag("read"); log_str(" FAIL\n"); goto done; }

    nonzero = 0;
    for (i = 0; i < 512; i++) if (buf[i]) { nonzero = 1; break; }
    sig_ok = (buf[510] == 0x55 && buf[511] == 0xAA);

    log_tag("sector0"); log_str("nonzero="); log_dec(nonzero);
    log_str(" sig=["); log_hex8(buf[510]); log_char(' '); log_hex8(buf[511]);
    log_str("] boot_sig:"); log_dec(sig_ok); log_nl();
    log_tag("RESULT"); log_str(" "); log_pass(nonzero && sig_ok); log_nl();

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
