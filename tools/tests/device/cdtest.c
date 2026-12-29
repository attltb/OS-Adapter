/*
 * tools/tests/cdtest.c
 *
 * OS Adapter Layer 2 scenario S48 — ATAPI CD read via DOS / MSCDEX.
 *
 * Verifies the whole CD read path from the guest: open + read D:\HELLO.TXT (a
 * file on the attached ISO) through the DOS file API → MSCDEX (loaded by FDAUTO's
 * CDROM.BAT) → the FreeDOS ATAPI CD driver → our ata.c ATAPI controller →
 * cd_backend → the meta:/TEST.ISO image file.  The file contains "CDOK".
 *
 * Requires the fixture's CD slot to carry a valid ISO9660 (see cdtest.ini) so the
 * guest's CDROM.BAT mounts it as D:.  If MSCDEX did not mount the CD the open
 * fails (status shown).
 */

#include <i86.h>
#include "test_lib.h"

/* INT 21h AH=3Dh open (AL=0 read), DS:DX=name → AX=handle, CF=error. */
extern unsigned int dos_open(const char *name);
#pragma aux dos_open =      \
    "mov ah, 3Dh"          \
    "mov al, 0"            \
    "int 21h"             \
    "jnc ok"              \
    "mov ax, 0FFFFh"      \
"ok:"                     \
    parm [dx]             \
    value [ax]            \
    modify [ax];

/* INT 21h AH=3Fh read, BX=handle, CX=count, DS:DX=buf → AX=bytes (CF=error). */
extern unsigned int dos_read(unsigned int handle, void *buf, unsigned int count);
#pragma aux dos_read =     \
    "mov ah, 3Fh"         \
    "int 21h"            \
    "jnc rok"            \
    "xor ax, ax"         \
"rok:"                   \
    parm [bx] [dx] [cx]  \
    value [ax]           \
    modify [ax];

extern void dos_close(unsigned int handle);
#pragma aux dos_close =    \
    "mov ah, 3Eh"         \
    "int 21h"            \
    parm [bx] modify [ax];

#define TAG "[CDTEST] "
static void log_tag(const char *key) { log_str(TAG); log_str(key); log_char('='); }

static char name[] = "D:\\HELLO.TXT";
static char buf[16];

int main(void)
{
    unsigned int h, n;
    int i, ok;

    log_str(TAG); log_str("begin\n");

    h = dos_open(name);
    log_tag("open"); log_str("D:\\HELLO.TXT handle="); log_hex16(h);
    log_str(" "); log_pass(h != 0xFFFF); log_nl();
    if (h == 0xFFFF) { log_tag("mscdex"); log_str(" FAIL — D: not mounted / file missing\n"); goto done; }

    for (i = 0; i < 16; i++) buf[i] = 0;
    n = dos_read(h, buf, 8);
    dos_close(h);

    ok = (n >= 4 && buf[0] == 'C' && buf[1] == 'D' && buf[2] == 'O' && buf[3] == 'K');
    log_tag("read"); log_str("bytes="); log_dec(n);
    log_str(" data='");
    for (i = 0; i < 4 && i < (int)n; i++) log_char(buf[i] >= 32 && buf[i] < 127 ? buf[i] : '?');
    log_str("' "); log_nl();
    log_tag("RESULT"); log_str(" "); log_pass(ok); log_nl();

done:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
