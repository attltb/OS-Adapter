/*
 * tools/tests/device/vga_dump.h — write each test frame to the guest disk.
 *
 * WHY.  Until now the only thing a scenario could say about a frame was a
 * number: "crc=7CB72A75", and on the other axis "crc=6085C489".  That detects a
 * difference and explains nothing, so every actual question — is it shifted? is
 * it repeated? is the palette wrong? — cost a screenshot round-trip, and with
 * one held frame per boot a 22-scenario catalogue would have needed hundreds of
 * boots to look at.
 *
 * The unit tester has always had READ_RECT next to VERIFY_RECT: the same
 * snapshot, returned as pixels instead of as a hash.  Only the client was
 * missing.  So a scenario now dumps its own frames to files on the guest disk
 * and one boot yields every frame it drew.
 *
 * Two properties matter and both come from using the device rather than
 * photographing a window:
 *
 *   - The bytes are the SAME BYTES the CRC was computed over.  A picture and
 *     its hash cannot drift apart, and nothing depends on when the capture was
 *     taken relative to the compositor.
 *   - It is axis-symmetric.  86Box implements the identical protocol, so the
 *     oracle produces its frames through the same code path with no host-side
 *     screenshot tooling on either side.
 *
 * Off by default: dumping every frame of every run would cost time and disk for
 * no reason.  The harness drops DUMP.TXT in with mcopy (tools/vga-frames.sh) —
 * empty or "*" for every step, or the hex step numbers to dump ("0A", or
 * "00 01 02 05 06 08" — anything that is not a hex digit separates).
 *
 * File format, little-endian, then raw BGRX rows of img_w * img_h:
 *
 *   0  4  magic "OSAF"
 *   4  2  version (2 — v1 carried the whole overscan rectangle instead)
 *   6  2  step number (the report's row label, hex when printed)
 *   8 12  the six dims ut_capture reports: image w,h / overscan w,h / image x,y
 *  20 ..  pixels
 *
 * The dims travel WITH the pixels on purpose.  The two axes disagree about
 * overscan, and that disagreement has already caused one wrong conclusion (a
 * pixel-identical frame hashing differently because a request meant different
 * rows on each side).  Recording what each axis claimed makes that visible
 * instead of assumed.
 *
 * WHAT IS CAPTURED is the IMAGE rectangle at the snapshot origin — the same
 * (0,0)-anchored rectangle every scenario already hands to ut_crc.  So the file
 * holds exactly the bytes the number beside it was computed from, and both axes
 * produce the same size, which makes a comparison need no alignment argument.
 *
 * It used to request the whole overscan rectangle, on the reasoning that a
 * superset cannot hide anything.  Measured, that was wrong on both counts: the
 * extra 17x14 came back uniform black on the oracle and empty on ours, so it
 * carried no information, and it made the two axes' frames different sizes
 * (657x414 against 640x400) so every look at them started with an alignment
 * question.  The oracle does not render a border to its own screen either — its
 * screenshots are the active image — so the overscan the protocol reports is an
 * internal raster size, not something a guest can see.
 */

#ifndef VGA_DUMP_H
#define VGA_DUMP_H

/* DOS handles.  Named apart from vga_rep.h / vga_hold.h so this header can be
 * included on its own — a scenario that wants frames should not have to also
 * pull in the report and hold channels in the right order. */
extern unsigned int dumpf_creat(const char __near *name);
#pragma aux dumpf_creat = "mov ah, 3Ch" "xor cx, cx" "int 21h" "jnc ok" "xor ax, ax" "ok:" \
    parm [dx] value [ax] modify [ax cx];

extern unsigned int dumpf_open(const char __near *name);
#pragma aux dumpf_open = "mov ax, 3D00h" "int 21h" "jnc ok" "xor ax, ax" "ok:" \
    parm [dx] value [ax] modify [ax];

extern unsigned int dumpf_read(unsigned int handle, char __near *buf, unsigned int len);
#pragma aux dumpf_read = "mov ah, 3Fh" "int 21h" "jnc ok" "xor ax, ax" "ok:" \
    parm [bx] [dx] [cx] value [ax] modify [ax];

extern void dumpf_write(unsigned int handle, const char __near *buf, unsigned int len);
#pragma aux dumpf_write = "mov ah, 40h" "int 21h" parm [bx] [dx] [cx] modify [ax];

extern void dumpf_close(unsigned int handle);
#pragma aux dumpf_close = "mov ah, 3Eh" "int 21h" parm [bx] modify [ax];

#define VGA_DUMP_OFF   (-2)     /* no DUMP.TXT — the ordinary run */
#define VGA_DUMP_ALL   (-1)     /* DUMP.TXT present, no number in it */
#define VGA_DUMP_LIST  (-4)     /* DUMP.TXT holds several steps — see below */

/* 2 KB of chunk buffer.  A frame is up to 800*600*4 = 1.9 MB, far past a 16-bit
 * buffer, so the port stream is pulled and flushed in pieces rather than
 * assembled in memory. */
#define VGA_DUMP_CHUNK 2048u

static unsigned char vga_dump_buf[VGA_DUMP_CHUNK];

/* Which steps a LIST gate selected.  One bit per step, so the catalogue fits and
 * the lookup is a shift rather than a search.
 *
 * ★512 STEPS, not 256.  vgafuzz runs 500 cases (0x000-0x1F3) and this was 32
 * bytes, so every id from 0x100 up was parsed, counted as "picked" — which is
 * what flips the gate into LIST mode — and then dropped by the range test.  The
 * run therefore honoured the gate and dumped NOTHING for those rows, which is
 * indistinguishable from a case that drew nothing.  Measured: a frame request
 * for "14B 178 188" came back empty with no diagnostic. */
#define VGA_DUMP_STEPS 512u
static unsigned char vga_dump_sel[VGA_DUMP_STEPS / 8u];

/* Parse one gate file into `sel`, returning the mode.  Two gates exist (frames
 * and the aperture, below) and they select DIFFERENT rows in practice: a picture
 * is what a `crc` question wants, the aperture bytes are what an `rb` question
 * wants, and asking both of everything costs megabytes of guest disk for the half
 * nobody is reading. */
static int vga_gate_parse(const char __near *fname, unsigned char *sel)
{
    int cached;
    char buf[64];
    unsigned int h, n, i, digits, picked;
    int v;

    cached = VGA_DUMP_OFF;

    h = dumpf_open(fname);
    if (h > 4u) {
        n = dumpf_read(h, buf, sizeof buf - 1);
        dumpf_close(h);
        cached = VGA_DUMP_ALL;              /* present at all = every step */
        if (n) {
            buf[n] = 0;
            /* Hex, because that is how every scenario LABELS its steps in the
             * report ("[SRFEAT] 0A ...").  One identifier for the row, the
             * file and the switch beats three that need converting.
             *
             * SEVERAL steps, not one: an investigation is normally about a
             * handful of rows of the same scenario, and one step per boot made
             * that six boots an axis.  Anything that is not a hex digit
             * separates, so "00 01 02 05 06 08" and "0,1,2" both read. */
            v = 0; digits = 0; picked = 0;
            for (i = 0; i <= n; i++) {
                char c = (i < n) ? buf[i] : 0;
                if      (c >= '0' && c <= '9') { v = v * 16 + (c - '0');      digits++; }
                else if (c >= 'A' && c <= 'F') { v = v * 16 + (c - 'A' + 10); digits++; }
                else if (c >= 'a' && c <= 'f') { v = v * 16 + (c - 'a' + 10); digits++; }
                else {
                    if (digits) {
                        if (v >= 0 && v < (int)VGA_DUMP_STEPS)
                            sel[v >> 3] |= (unsigned char)(1u << (v & 7u));
                        picked++;
                    }
                    v = 0; digits = 0;
                }
            }
            if (picked) cached = VGA_DUMP_LIST;
        }
    }
    return cached;
}

/* Read once, cache: the gate is consulted at every step. */
static int vga_dump_mode(void)
{
    static int cached = -3;
    if (cached == -3) cached = vga_gate_parse("DUMP.TXT", vga_dump_sel);
    return cached;
}

/* Does this gate select `step`?  Same test both gates use. */
static int vga_gate_takes(int mode, unsigned int step, const unsigned char *sel)
{
    if (mode == VGA_DUMP_OFF) return 0;
    if (mode == VGA_DUMP_LIST)
        return (step < VGA_DUMP_STEPS) && (sel[step >> 3] & (1u << (step & 7u))) ? 1 : 0;
    return 1;                                     /* VGA_DUMP_ALL */
}

/* Write the CURRENT capture to F<nn>.RAW.  `dims` is what the caller's own
 * ut_capture() returned — this deliberately does NOT capture again, because a
 * second capture would take a second snapshot and the file would then show a
 * different frame from the one the CRC beside it was computed over.  Sharing
 * the caller's capture is the whole reason the picture and the hash agree.
 *
 * Silent when the gate is off, so a scenario can call it unconditionally. */
static void vga_dump_frame(unsigned int step, const unsigned int *dims)
{
    static char name[12] = { 'F', '0', '0', '.', 'R', 'A', 'W', 0 };
    unsigned char hdr[20];
    unsigned int fh, i, n;
    unsigned long total;
    int mode;

    mode = vga_dump_mode();
    if (!vga_gate_takes(mode, step, vga_dump_sel)) return;

    if (!dims[0] || !dims[1]) return;

    {   /* F<hh>.RAW — the same hex digits the report prints for this row, so a
         * file and a table row identify each other with no arithmetic.
         *
         * THREE digits above 0xFF, two below.  Two digits alone would map step
         * 0x14B onto "F4B.RAW" — the name case 0x04B already owns — so the two
         * rows would overwrite each other and the survivor would be read as the
         * other one's frame.  Keeping two digits for the low range leaves every
         * existing scenario's filenames exactly as they were. */
        static const char H[] = "0123456789ABCDEF";
        char *d = name + 1;
        if (step > 0xFFu) *d++ = H[(step >> 8) & 0xFu];
        *d++ = H[(step >> 4) & 0xFu];
        *d++ = H[step & 0xFu];
        *d++ = '.'; *d++ = 'R'; *d++ = 'A'; *d++ = 'W'; *d = 0;
    }

    fh = dumpf_creat(name);
    if (fh <= 4u) return;

    hdr[0] = 'O'; hdr[1] = 'S'; hdr[2] = 'A'; hdr[3] = 'F';
    hdr[4] = 2;   hdr[5] = 0;
    hdr[6] = (unsigned char)step;  hdr[7] = (unsigned char)(step >> 8);
    for (i = 0; i < 6u; i++) {
        hdr[8 + i * 2u]      = (unsigned char)dims[i];
        hdr[8 + i * 2u + 1u] = (unsigned char)(dims[i] >> 8);
    }
    dumpf_write(fh, (const char __near *)hdr, sizeof hdr);

    /* The image rectangle at the snapshot origin — see the note above. */
    if (!ut_read_rect(dims[0], dims[1], 0, 0)) {
        dumpf_close(fh);
        return;
    }

    total = (unsigned long)dims[0] * (unsigned long)dims[1] * 4UL;
    while (total != 0UL) {
        n = (total > (unsigned long)VGA_DUMP_CHUNK)
            ? VGA_DUMP_CHUNK : (unsigned int)total;
        ut_read_bytes(vga_dump_buf, n);
        dumpf_write(fh, (const char __near *)vga_dump_buf, n);
        total -= (unsigned long)n;
    }
    dumpf_close(fh);
}

/* ---- the APERTURE dump (gate file VDUMP.TXT) ---------------------------- *
 *
 * WHY a second channel.  `rb` is a CRC over what the CPU reads back through the
 * 0xA0000 window, so when it disagrees with the oracle the number says "these
 * 32 KB differ" and nothing else — the same dead end `crc` was in before frames
 * (§CRC 로 원인 찾기 금지).  The bytes ARE the channel here, so dumping them makes
 * an rb mismatch as readable as a picture: which offsets differ, and whether ours
 * is shifted, plane-swapped, or carrying a value the oracle never wrote.
 *
 * Axis-symmetric for free: this reads the guest's own aperture with the guest's
 * own registers, so no host tooling is involved and 86Box produces its file
 * through the identical code.
 *
 * A SECOND pass over the window, deliberately.  Reads do not change VRAM, so the
 * dump cannot alter what the rb beside it hashed; the only state a read touches
 * is the latch, and the case is over.  Cheap enough to call unconditionally —
 * silent when VDUMP.TXT is absent, which is every ordinary run (the report is
 * byte-identical, so a frozen golden stays valid).
 *
 *   0  4  magic "OSAV"
 *   4  2  version (1)
 *   6  2  step number (the report's row label)
 *   8  4  byte count that follows
 *  12 ..  the aperture bytes, offset 0 first
 */
static unsigned char vga_vdump_sel[VGA_DUMP_STEPS / 8u];

static int vga_vdump_mode(void)
{
    static int cached = -3;
    if (cached == -3) cached = vga_gate_parse("VDUMP.TXT", vga_vdump_sel);
    return cached;
}

static void vga_dump_aperture(unsigned int step, unsigned int nbytes)
{
    static char name[12] = { 'V', '0', '0', '.', 'R', 'A', 'W', 0 };
    unsigned char __far *ap = (unsigned char __far *)0xA0000000UL;
    unsigned char hdr[12];
    unsigned int fh, off, n, i;

    if (!vga_gate_takes(vga_vdump_mode(), step, vga_vdump_sel)) return;

    {   /* Three hex digits above 0xFF — see vga_dump_frame's note; without it
         * step 0x14B lands on the name step 0x04B already owns. */
        static const char H[] = "0123456789ABCDEF";
        char *d = name + 1;
        if (step > 0xFFu) *d++ = H[(step >> 8) & 0xFu];
        *d++ = H[(step >> 4) & 0xFu];
        *d++ = H[step & 0xFu];
        *d++ = '.'; *d++ = 'R'; *d++ = 'A'; *d++ = 'W'; *d = 0;
    }

    fh = dumpf_creat(name);
    if (fh <= 4u) return;

    hdr[0] = 'O'; hdr[1] = 'S'; hdr[2] = 'A'; hdr[3] = 'V';
    hdr[4] = 1;   hdr[5] = 0;
    hdr[6] = (unsigned char)step;  hdr[7] = (unsigned char)(step >> 8);
    hdr[8]  = (unsigned char)nbytes;         hdr[9]  = (unsigned char)(nbytes >> 8);
    hdr[10] = 0;                             hdr[11] = 0;
    dumpf_write(fh, (const char __near *)hdr, sizeof hdr);

    for (off = 0; off < nbytes; off += n) {
        n = nbytes - off;
        if (n > VGA_DUMP_CHUNK) n = VGA_DUMP_CHUNK;
        for (i = 0; i < n; i++)
            vga_dump_buf[i] = ap[off + i];
        dumpf_write(fh, (const char __near *)vga_dump_buf, n);
    }
    dumpf_close(fh);
}

#endif /* VGA_DUMP_H */
