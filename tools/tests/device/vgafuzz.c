/*
 * tools/tests/device/vgafuzz.c — differential fuzz of the VGA/Cirrus datapath
 * against the reference, one seeded case at a time.
 *
 * WHY THIS EXISTS, and why the app-level approach it replaces could not work.
 *
 * Every verifier we had asked an APP, or a recording of one, to reach a state
 * and then compared the result.  Two properties of that made it unreliable in a
 * way no amount of care fixed:
 *
 *   - the app is not a fixed input.  It lives on a frozen master image that
 *     carries guest-side state calibrated against whatever our device did the
 *     day it was frozen (SciTech SDD's UVCONFIG.DAT is the measured example), so
 *     an app failure is not evidence about the device until that state is ruled
 *     out separately.
 *   - the state it reaches is a hand-authored catalogue.  A catalogue can only
 *     compare what somebody enumerated, and twice this month the thing that was
 *     wrong was a field nobody had listed — the 24bpp row offset and SR07's
 *     aperture nibble both sat in our VBIOS tables while every row passed.
 *
 * And there is no trustworthy "before" inside our own history to bisect against:
 * the VGA path has 185 commits and the Cirrus card layer was written from
 * scratch this month, so reverting to any commit of ours only says "not in that
 * diff" — never "not ours".  The only baseline that is not our own work is the
 * reference implementation.  So compare against IT, per case, and generate the
 * cases instead of curating them.
 *
 * HOW IT AVOIDS THE FOUR WAYS THIS IDEA NORMALLY FAILS
 *
 * 1. The input is generated INSIDE THE GUEST from a seed, not injected by the
 *    host.  The same .COM runs on both axes and derives every register value and
 *    every VRAM byte from the same arithmetic, so the two machines receive
 *    identical input by construction.  There is nothing to record and nothing to
 *    replay — the failure mode that made recordings unusable does not exist here.
 *
 * 2. The randomness is CONSTRAINED, not uniform.  A uniformly random CRTC is an
 *    illegal raster that both emulators decline to draw, and five hundred such
 *    cases agree perfectly while proving nothing.  Each case starts from a legal
 *    mode and perturbs a DECLARED set of fields through a per-field mask, then
 *    re-asserts the four bits that decide whether a picture exists at all
 *    (see stabilize()).
 *
 * 3. Hundreds of cases per BOOT.  A case costs a settle and a capture, not a
 *    machine start; the report streams to disk a row at a time so the case count
 *    is bounded by patience rather than by the 64 KB a small-model .COM can hold.
 *
 * 4. A mismatch hands back PIXELS, not a hash.  `dump=N` re-reads the failing
 *    rectangle with READ_RECT and prints its head, because a CRC that says
 *    "different" and nothing else is exactly what cost this project its last
 *    several sessions.  The bytes are the same ones the CRC was computed over,
 *    so the picture and the number cannot disagree.
 *
 * WHAT A ROW ASSERTS.  Two independent channels, both guest-read so the oracle
 * needs no patch: `crc` is the screen the mode produced, and `rb` is a hash of
 * VRAM read back through the aperture — the write path and the read path, which
 * fail differently and have both failed here before.
 */

#include <i86.h>
#include "test_lib.h"
#include "vga_rep.h"
#include "vga_stab.h"
/* Point 4 above ("a mismatch hands back PIXELS") had no client here: the header
 * promised `dump=N` and the scenario never included the dumper, so every
 * question this fuzz raised had to be answered from a hash.  It is the same
 * gate every other scenario uses — DUMP.TXT selects cases by their REPORT index
 * (tools/vga-frames.sh), absent file = dump nothing = the ordinary run — so the
 * frozen golden is unaffected by its presence.
 *
 * The gate indexes cases 00-FF only (one bit per step, two hex digits in the
 * filename).  This suite runs 500, so cases 100 and up cannot be selected yet;
 * they are reachable by narrowing the run, not by this switch. */
#include "vga_dump.h"

/*
 * ★ALWAYS-DIFFERENT ROWS, left alone deliberately (2026-07-29).
 *
 * Five `dims` rows differ from the oracle and are NOT a rule mismatch — our
 * geometry computes the SAME number the oracle does.  Verified by replaying
 * case 040 with tools/tests/device/clgeom.c and reading our own [geom]:
 * `cirrus_geom OK w=2560`, exactly the oracle's 0x0A00.  Two pre-existing
 * differences, both made visible when the 8bpp-double-rate fix doubled these
 * widths past a threshold they used to sit under:
 *
 *   040 / 0C8 / 145 — OUR SURFACE CANNOT HOLD IT.  The computed rasters are
 *     2560 / 3200 / 2560 wide and GUEST_SURFACE_W was 1600 (2560 since §std-16m), so
 *     vbe_render.c's `if (g.w > dst->w) return` publishes nothing and the
 *     PREVIOUS size is what gets reported (640 / 800 / 640).  1600x1200 is the
 *     VBE maximum we advertise, and vga_state.h keeps "advertised max ==
 *     surface size == emulatable max" as one truth on purpose; a guest asking
 *     for 2560 is outside what this machine claims to be.  86Box sizes its
 *     window to hdisp and has no such ceiling.
 *
 *   0FA / 190 — DIFFERENT RENDERER, not a different width.  GR06 bit0 is clear
 *     (0x0E / 0x0A), so vga_alphanumeric() sends these to the TEXT path and the
 *     text geometry (720x400) is what we publish.  The reference lets its
 *     Cirrus pass override last and renders them packed, hence 1440.  That
 *     precedence is a decision we already measured — `9e4d0f3` made the alpha
 *     bits win SR07 and moved crc 27 -> 25 — so it is not reopened on the
 *     strength of two rows.
 *
 * Neither is "we draw it differently": one is "we decline to draw it", the
 * other is "we send it elsewhere".  Both stay as known divergences.  If either
 * decision is revisited (surface ceiling, alpha/SR07 precedence), these five
 * rows are the ones that move.
 */

#define TAG "[VGAFUZZ] "

extern void dos_putch(char c);
#pragma aux dos_putch = "mov ah, 02h" "int 21h" parm [dl] modify [ax];
extern void int10_set_mode(unsigned char mode);
#pragma aux int10_set_mode = "mov ah, 00h" "int 10h" parm [al] modify [ax];
extern unsigned int vbe_set_mode(unsigned int mode);
#pragma aux vbe_set_mode = "mov ax, 4F02h" "int 10h" parm [bx] value [ax];

/* ---- streaming report -------------------------------------------------- *
 * One row at a time to disk.  report_to_file() buffers the whole report and
 * that ceiling is real — 500 rows do not fit in a small-model .COM, and the
 * one time this suite overran a report buffer it did so SILENTLY, losing rows
 * from the file that the screen still showed. */
static char line[256];
static unsigned int line_n;
static unsigned int rep_h;

static void emit(char c)
{
    if (line_n < sizeof line - 1) line[line_n++] = c;
    log_char(c);
    if (c == '\n') {
        dos_putch('\r'); dos_putch(c);
        if (rep_h > 4u) dos_write(rep_h, line, line_n);
        line_n = 0;
    } else {
        dos_putch(c);
    }
}
static void say(const char *s) { while (*s) emit(*s++); }
static void nl(void) { emit('\n'); }
static void hex(unsigned long v, unsigned int d)
{
    static const char H[] = "0123456789ABCDEF";
    while (d--) emit(H[(unsigned int)((v >> (d * 4)) & 0xF)]);
}

/* ---- seeded generator --------------------------------------------------- *
 * A 32-bit LCG (Numerical Recipes constants).  Deterministic and identical on
 * both axes; the case index seeds it, so any single case can be re-run alone by
 * its number without replaying the ones before it. */
static unsigned long rng;
static void     rseed(unsigned long s) { rng = s * 1664525UL + 1013904223UL; }
static unsigned rnext(void)
{
    rng = rng * 1664525UL + 1013904223UL;
    return (unsigned)((rng >> 16) & 0xFFFFu);
}

static void reg_w(unsigned int iport, unsigned char idx, unsigned char v)
{ out_byte(iport, idx); out_byte(iport + 1u, v); }
static unsigned char reg_r(unsigned int iport, unsigned char idx)
{ out_byte(iport, idx); return in_byte(iport + 1u); }

/* Attribute controller: index and data share 0x3C0 and a flip-flop selects
 * which.  Reading 0x3DA resets it to "index next" — the one safe way to get
 * into a known state from arbitrary prior state. */
static void attr_w(unsigned char idx, unsigned char v)
{
    (void)in_byte(0x3DA);
    out_byte(0x3C0, idx);
    out_byte(0x3C0, v);
    out_byte(0x3C0, 0x20);          /* re-enable palette (PAS) */
}

/* ---- the base modes ----------------------------------------------------- *
 * Legal starting points, entered the way a program would.  Perturbation moves
 * away from these; it never starts from nothing. */
#define BASE_N 6
static const struct { unsigned char kind; unsigned int val; const char *name; } BASE[BASE_N] = {
    { 0u, 0x03u, "text80x25"   },   /* kind 0 = INT 10h mode number */
    { 0u, 0x12u, "planar640"   },
    { 0u, 0x13u, "packed320"   },
    { 1u, 0x00u, "modeX320"    },   /* kind 1 = 13h then unchain (SR04 bit3) */
    { 2u, 0x101u,"svga640x8"   },   /* kind 2 = VBE mode number */
    { 2u, 0x103u,"svga800x8"   },
};

/* ---- the perturbation set ----------------------------------------------- *
 * Declared, masked, and chosen for the layer that has actually been wrong here:
 * what the datapath does with a byte and how the scan-out walks VRAM.  A mask
 * keeps every write inside the field it names, so a case is a legal machine in
 * an unusual state rather than a machine fed noise.
 *
 * ★THE SET IS A PROPERTY OF THE CARD, and three of the thirteen slots were
 * Cirrus indices.  Run on an S3 they perturb nothing: SR07 does not exist there
 * (it reads 0xFF in all 500 rows), GR0B is a Cirrus extension, and CR1B is the
 * Cirrus offset/start extension — so a third of the fuzz was measuring the same
 * standard-VGA state over and over while the card's own extensions were never
 * touched.  The S3 table puts this card's equivalents in those three slots:
 * CR31 (bank enable / 1024-2048 width / enhanced memory mapping / start bits
 * 16-17), CR51 (start 16-17, bank 4-5, row-offset 8-9) and CR69 (start 16-20).
 *
 * SAME LENGTH, SAME ORDER, ON PURPOSE.  A case is a seeded PRNG walk and every
 * slot consumes exactly one draw, so a table of a different length would shift
 * the whole fill sequence and invalidate the OTHER card's golden as well.  With
 * the count fixed, the Cirrus rows are bit-for-bit what they were. */
struct pert_ent { unsigned int port; unsigned char idx, mask; const char *name; };

static const struct pert_ent PERT_CIRRUS[] = {
    { 0x3C4, 0x01, 0x08, "SR01" },  /* dot clock /2 = character clock width    */
    { 0x3C4, 0x04, 0x0C, "SR04" },  /* chain-4 / odd-even                      */
    { 0x3C4, 0x07, 0xFF, "SR07" },  /* Cirrus packed + pixel format + aperture  */
    { 0x3CE, 0x05, 0x70, "GR05" },  /* write mode shift / 256-colour shift      */
    { 0x3CE, 0x06, 0x0F, "GR06" },  /* alpha, chain oe, memory-map window       */
    { 0x3CE, 0x0B, 0x21, "GR0B" },  /* bank granularity + dual bank             */
    { 0x3D4, 0x09, 0x9F, "CR09" },  /* max scan line + double scan              */
    { 0x3D4, 0x13, 0xFF, "CR13" },  /* offset (pitch)                           */
    { 0x3D4, 0x14, 0x40, "CR14" },  /* dword mode                               */
    { 0x3D4, 0x17, 0x63, "CR17" },  /* byte/word/dword + address wrap           */
    { 0x3D4, 0x1B, 0x1F, "CR1B" },  /* Cirrus offset bit8 + display start bits  */
    { 0x3D4, 0x0C, 0xFF, "CR0C" },  /* display start high                       */
    { 0x3D4, 0x0D, 0xFF, "CR0D" },  /* display start low                        */
};

static const struct pert_ent PERT_S3[] = {
    { 0x3C4, 0x01, 0x08, "SR01" },  /* dot clock /2 = character clock width    */
    { 0x3C4, 0x04, 0x0C, "SR04" },  /* chain-4 / odd-even                      */
    { 0x3D4, 0x31, 0x3B, "CR31" },  /* bank enable / width / enhanced map / MA16-17 */
    { 0x3CE, 0x05, 0x70, "GR05" },  /* write mode shift / 256-colour shift      */
    { 0x3CE, 0x06, 0x0F, "GR06" },  /* alpha, chain oe, memory-map window       */
    { 0x3D4, 0x51, 0x3F, "CR51" },  /* start 16-17 / bank 4-5 / row offset 8-9  */
    { 0x3D4, 0x09, 0x9F, "CR09" },  /* max scan line + double scan              */
    { 0x3D4, 0x13, 0xFF, "CR13" },  /* offset (pitch)                           */
    { 0x3D4, 0x14, 0x40, "CR14" },  /* dword mode                               */
    { 0x3D4, 0x17, 0x63, "CR17" },  /* byte/word/dword + address wrap           */
    { 0x3D4, 0x69, 0x1F, "CR69" },  /* display start 16-20 (S3 ma_ext)          */
    { 0x3D4, 0x0C, 0xFF, "CR0C" },  /* display start high                       */
    { 0x3D4, 0x0D, 0xFF, "CR0D" },  /* display start low                        */
};

static const struct pert_ent *PERT = PERT_CIRRUS;
#define PERT_N (sizeof PERT_CIRRUS / sizeof PERT_CIRRUS[0])

/* Which card is under us, decided the way a driver decides it.
 *
 * SR06 is the Cirrus extension lock: writing 0x12 unlocks SR07-SR1F and the
 * value reads back.  On the S3 that index is not a register at all and reads
 * 0xFF, which is the same fact the p= column has been reporting all along.  The
 * write is idempotent on Cirrus (the VBIOS leaves the extensions unlocked, which
 * is why SR07 was perturbable in the first place), so this costs the Cirrus axis
 * nothing.
 *
 * The S3's own extended CRTC is locked instead, by CR38/CR39 — a driver writes
 * 0x48/0xA5 there before touching CR31-CR6F, and without it the reference simply
 * drops the writes (so the fuzz would perturb nothing and prove nothing). */
static void select_pert_set(void)
{
    reg_w(0x3C4, 0x06, 0x12);
    if (reg_r(0x3C4, 0x06) == 0x12) { PERT = PERT_CIRRUS; return; }
    PERT = PERT_S3;
    reg_w(0x3D4, 0x38, 0x48);       /* unlock CR2D-CR3F  */
    reg_w(0x3D4, 0x39, 0xA5);       /* unlock CR40-CR6F  */
}

/*
 * Re-assert the bits that decide whether there is a picture AT ALL.
 *
 * Without this the fuzz spends most of its cases comparing two blank screens,
 * which agree trivially — the "500 green results that prove nothing" failure.
 * Four bits, each measured to matter:
 *   SR00 = 0x03   sequencer out of reset (a reset sequencer draws nothing)
 *   SR01 bit5 = 0 screen on (86Box reads this literally as scrblank)
 *   CR17 bit7 = 1 CRTC out of hardware reset — 86Box gates its screen-size
 *                 update on it, so with it clear the reported geometry is
 *                 whatever the value happened to be when the bit went away
 *   AR10 PAS      attribute controller enabled, palette address source set
 */
static void stabilize(void)
{
    reg_w(0x3C4, 0x00, 0x03);
    reg_w(0x3C4, 0x01, (unsigned char)(reg_r(0x3C4, 0x01) & 0xDFu));
    reg_w(0x3D4, 0x17, (unsigned char)(reg_r(0x3D4, 0x17) | 0x80u));
}

/* Seeded VRAM through the aperture — the WRITE path, in whatever state the
 * perturbation left it.  Bounded to 32 KB: enough to cover the first rows of
 * every base mode's surface (which is what the CRC rectangle looks at) without
 * making a case cost a second. */
#define FILL_BYTES 0x8000u
static void fill_vram(void)
{
    unsigned char __far *p = (unsigned char __far *)0xA0000000UL;
    unsigned int i;
    for (i = 0; i < FILL_BYTES; i++)
        p[i] = (unsigned char)(rnext() & 0xFFu);
}

/* Hash VRAM back through the same aperture — the READ path.  Deliberately a
 * separate channel from the screen: a scan-out defect and a store defect look
 * identical in a frame CRC and completely different here. */
static unsigned long readback(void)
{
    unsigned char __far *p = (unsigned char __far *)0xA0000000UL;
    unsigned long crc = 0xFFFFFFFFUL;
    unsigned int i, j;
    for (i = 0; i < FILL_BYTES; i++) {
        crc ^= (unsigned long)p[i];
        for (j = 0; j < 8u; j++)
            crc = (crc >> 1) ^ (0xEDB88320UL & (unsigned long)(-(long)(crc & 1UL)));
    }
    return crc ^ 0xFFFFFFFFUL;
}

static int g_ut;

/* ---- CASES.TXT — run a SUBSET of the cases ------------------------------- *
 *
 * Sound because a case is a closed system: run_case() reseeds from the case
 * index alone (`rseed(c * 2654435761 + 12345)`) and re-enters mode 0x03 before
 * touching anything, so case 0x078 builds the identical machine whether it is
 * reached after 120 predecessors or as the only case in the run.  Skipping
 * cannot shift what a later case does.
 *
 * WHY IT EXISTS.  Investigating one failing row cost a whole 500-case boot on
 * each axis — five minutes an axis, for one picture.  The gate makes that a few
 * seconds, which is the difference between reading two cases in a session and
 * reading all of them.
 *
 * ABSENT = every case, so an ordinary run is byte-identical and the frozen
 * golden stays valid.  A gated run is for LOOKING, never for judging: its report
 * is missing rows by construction, and vga-golden.sh would read every one of
 * them as a difference.  The banner still prints the full count for exactly that
 * reason — it is part of the golden's identity and does not describe this run. */
static unsigned char g_case_sel[VGA_DUMP_STEPS / 8u];

static int case_selected(unsigned int c)
{
    static int mode = -3;
    if (mode == -3) mode = vga_gate_parse("CASES.TXT", g_case_sel);
    if (mode == VGA_DUMP_OFF) return 1;
    return vga_gate_takes(mode, c, g_case_sel);
}

static void run_case(unsigned int c)
{
    unsigned int dims[8];
    unsigned long crc = 0, rb;
    unsigned int b, i;

    rseed((unsigned long)c * 2654435761UL + 12345UL);

    /* Back to text first so a case cannot inherit the previous one's raster. */
    int10_set_mode(0x03);

    b = rnext() % BASE_N;
    if (BASE[b].kind == 0u) {
        int10_set_mode((unsigned char)BASE[b].val);
    } else if (BASE[b].kind == 1u) {
        int10_set_mode(0x13);
        reg_w(0x3C4, 0x04, (unsigned char)(reg_r(0x3C4, 0x04) & ~0x08u));
    } else {
        if (vbe_set_mode(BASE[b].val) != 0x004Fu) {
            say(TAG); hex(c, 3); say(" base="); say(BASE[b].name);
            say("  SKIP (mode refused)"); nl();
            return;
        }
    }

    say(TAG); hex(c, 3); say(" base="); say(BASE[b].name); say(" p=");

    /* Perturb: each field either keeps its mode-set value or takes a seeded one.
     * Printing the RESULT (read back) rather than what we wrote — a register
     * that ignores part of a write is itself a difference worth catching, and
     * the two axes must agree on what stuck. */
    for (i = 0; i < PERT_N; i++) {
        unsigned int r = rnext();
        if (r & 0x100u) {                       /* ~half the fields move */
            unsigned char cur = reg_r(PERT[i].port, PERT[i].idx);
            unsigned char nv  = (unsigned char)((cur & ~PERT[i].mask) |
                                                ((unsigned char)r & PERT[i].mask));
            reg_w(PERT[i].port, PERT[i].idx, nv);
        }
    }
    stabilize();
    for (i = 0; i < PERT_N; i++) {
        if (i) emit('/');
        hex(reg_r(PERT[i].port, PERT[i].idx), 2);
    }

    fill_vram();
    rb = readback();

    /* The bytes behind the rb number, for the rows a VDUMP.TXT gate names.  Off
     * in an ordinary run (no gate file), and a second read pass cannot change
     * what rb hashed — see vga_dump.h §aperture. */
    vga_dump_aperture(c, FILL_BYTES);

    /* Stop the frame depending on WHEN it was captured — measured, not
     * defensive: two runs of this binary on the same build disagreed on 21 of
     * 500 rows, every one of them base=text80x25 and every one of them in `crc`
     * alone (p/rb/dims were identical across both runs).  That is the text
     * cursor and the attribute blink, and a number that flips on its own cannot
     * be a verdict.  vga_stab.h also forces the repaint the ORACLE needs: a case
     * built from register writes plus an A0000 fill dirties nothing 86Box
     * watches when the mode's window is elsewhere (text pages live at B8000), so
     * without it the oracle can hash the PREVIOUS case's picture.
     * After the p= print, so the report still shows the state the case built. */
    vga_freeze_blink();

    /* Capture until the SCREEN STOPS MOVING, not once after three retraces.
     *
     * A single settle-then-capture was measuring the capture instant as much as
     * the case.  Measured, one boot, capturing every case twice: 207 of 500 rows
     * gave two different CRCs for the same state, and in every base mode
     * (planar640 54, modeX320 38, packed320 36, svga640x8 31, svga800x8 29,
     * text80x25 19) — so three guest-visible retraces are not a promise that the
     * host has produced the frame for the state just programmed.  The text rows
     * were worse than stale, they were unrepeatable: the visible page in a text
     * case is the CONSOLE this report is printing to, so its content is still
     * being written while the frame is captured.
     *
     * Two consecutive agreeing CRCs is the same end-of-run test the sweep script
     * uses on whole runs (verify-vga.sh wait_settled), applied per case: a still
     * screen hashes identically twice, a moving one does not.  `s=` reports how
     * many rounds it took — DIAGNOSTIC, never a verdict, because the two axes
     * have no reason to converge in the same number of frames.  s= at the cap
     * means it never settled, and that row's crc is worth nothing.
     */
    if (g_ut) {
        unsigned long prev = 0;
        unsigned int  tries, rounds = 0, ok = 0, got = 0;
        for (tries = 1; tries <= 8u; tries++) {
            ut_settle(3);
            if (!ut_capture(0x01, dims)) break;
            got = 1; rounds = tries;
            /* (0,0) = the image origin.  The device adds its own border inset
             * (test_lib.h); passing dims[4],dims[5] here — which this alone of
             * all the scenarios used to do — added it a SECOND time on the axis
             * that draws a border, so the two sides hashed different rectangles
             * of the same picture and `crc` could not be read at all.  Measured
             * on the frames this scenario now dumps: cases 000/007/04A are
             * byte-identical on both axes at the image origin, and all three were
             * reported as crc mismatches. */
            if (!ut_crc(dims[0], dims[1], 0, 0, &crc)) break;
            if (tries > 1u && crc == prev) { ok = 1; break; }
            prev = crc;
        }
        if (got) {
            /* The SETTLED capture, shared with the crc above — vga_dump_frame
             * does not capture again, so the picture and the number beside it
             * are the same bytes (vga_dump.h). */
            vga_dump_frame(c, dims);
            say("  "); hex(dims[0], 4); say("x"); hex(dims[1], 4);
            if (ok) { say(" crc="); hex(crc, 8); }
            else    { say(" crc=FAIL"); }
            say(" s="); hex((unsigned long)rounds, 1);
        } else {
            say("  noracle");
        }
    } else {
        say("  noracle");            /* no unit tester: rb is still judged */
    }
    say(" rb="); hex(rb, 8);
    nl();
}

int main(void)
{
    /* The case count is part of the GOLDEN's identity: it is printed in the
     * banner below and every case index is a row key, so changing it invalidates
     * a frozen oracle.  Change it and re-freeze in the same commit, or the next
     * session reads a stale golden's missing rows as a device difference. */
    unsigned int c, n = 500u;

    rep_h = dos_creat("VGAREP.TXT");

    /* Pick the card's own perturbation set BEFORE the first case, and once —
     * the p= column is only comparable across a run if every row was built from
     * the same table.  Deliberately NOT printed in the banner: that line is part
     * of the golden's identity on both axes, and the other card's frozen answers
     * are worth more than a token that the p= column already implies. */
    select_pert_set();

    g_ut = ut_arm();
    say(TAG); say("begin cases="); hex(n, 3);
    say(" ut="); hex((unsigned long)g_ut, 1); nl();

    for (c = 0; c < n; c++)
        if (case_selected(c)) run_case(c);

    int10_set_mode(0x03);
    say(TAG); say("end"); nl();
    if (rep_h > 4u) dos_close(rep_h);
    return 0;
}
