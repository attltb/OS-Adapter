/*
 * tools/tests/device/vgamsetv.c — vgamset.c against the S3 ViRGE catalogue.
 *
 * Same replay body, different recordings.  A mode-set stream is replayed
 * VERBATIM and carries the recorded card's EXTENSION registers inside it
 * (SR>=07 / GR>=09 / CR>=19), so a Cirrus stream says nothing on an S3 and the
 * two axes cannot share one table — the generated headers state this themselves
 * and tell you to re-record on the target card.
 *
 * WHY THIS AXIS HAD TO EXIST.  Every Windows 3.1 recording in the tree was taken
 * on Cirrus (w31std / w31cir / w31256 / w3164k / w3116m / w3116m640 / w3116m800,
 * all #define SCEN_CARD "cirrus").  So no axis anywhere had ever driven an S3
 * through a Windows mode set — and 640x480 16.7M came out broken on the ViRGE
 * master while the 500-case differential fuzz stayed green.  The fuzz perturbs
 * outward from legal modes; it does not synthesize a driver's stream, and the
 * mode it never reached is the mode that broke.
 *
 * The recordings are made by tools/virge-win31-record.sh (17 modes the driver
 * accepts, measured) and folded by
 *
 *     tools/scen-catalog-gen.py --card s3_virge --dir tools/tests/device/cards/s3_virge
 *
 * Folding is not tidiness: a generated table is ~23 KB of C, a .COM holds all
 * its data in ONE 64 KB DGROUP, and 17 raw tables are 390 KB.  vgacase already
 * died of exactly that ceiling once, silently, for three days.
 *
 * ★WHAT THIS AXIS JUDGES, and what it deliberately does not.  Here: did the
 * stream RESOLVE the same on both axes — dims, the kept register state, and the
 * bytes the aperture window lands on.  Not: does the card then draw the same
 * picture.  This scenario has no write side at all, so its CRC column measures
 * whatever mode 03 and the VBIOS happened to leave in VRAM.  The picture is
 * vgarender-virge's question, against the same streams, with a pattern this one
 * has no business painting.
 *
 * ★CORRECTION 2026-08-11 — that caveat used to read "each axis's VBIOS ...
 * which is firmware rather than us", and it sent a session hunting a firmware
 * difference that does not exist under this ini.  vgamset-virge.ini pins BOTH
 * axes to the same real ROM (`video_bios = real` = 86c375_1.bin), and our run
 * log says so: "[VGA] real S3 ViRGE VBIOS (86c375_1) ROM registered".  Same
 * firmware, same mode 03 — so a CRC that differs here is NOT excused, it needs
 * an explanation.  The seven that do are now split and explained:
 *
 *   15 17 18 1B 1E   86Box's hi-colour expansion, an upstream defect measured
 *                    against the ViRGE databook — NOT ours, and not closable
 *                    from our side (docs/oracle/UPSTREAM-DEFECTS.md §1.10)
 *   14 1A            a separate question: the oracle's VRAM carries MORE
 *                    leftovers than ours (content rows 82/175 and 52/138), and
 *                    these are exactly the two rows whose oracle value moved at
 *                    the 2026-08-11 re-freeze.  Open.
 */
#define SCEN_CATALOG_S3_VIRGE 1
#define TAG "[VGAMSETV] "

/* ★Steps 14 and 1A have no oracle for their screen CRC, and that is MEASURED,
 * not a concession.  Both are rows where the oracle's VRAM carries far more
 * left-over content than ours (content rows 175 vs 82 and 138 vs 52, and the
 * oracle's are DISCONTINUOUS while ours are one block), i.e. the CRC there is
 * hashing memory nobody wrote — the same thing vgamset.c's `rb` comment warns
 * about, one column over.  Such a value is not a property of the device, and it
 * does not hold still:
 *
 *     step 1A   905afb55 (axis created)  62F22412
 *               2ba2d4a4 (re-freeze)     1739ABF2
 *               2026-08-11, 3 runs       EBAB147F   (stable within the batch)
 *
 * Three measurement occasions, three values, each rock-steady inside its own
 * batch — while the other five divergent rows (15/17/18/1B/1E) came back BYTE
 * IDENTICAL across the same three runs and equal to the frozen golden.  So the
 * axis's execution is deterministic and the movement belongs to these two rows.
 * Both moves happened across a fixture rebuild, which is also what moved the
 * Cirrus vgamset row 06 (77b5b827) — same signature, same class.
 *
 * A row that cannot hold still is worse than useless in a golden: it is a
 * permanent red that hides the next real regression.  dims/regs/rb/hdr still
 * assert on these rows, which is what this axis says it judges. */
#define VGA_MSET_CRC_NORACLE(s)  ((s) == 0x14u || (s) == 0x1Au)
/* Add the S3 pitch extension (CR51) to the shared register channel.  It is a
 * per-card opt-in because on Cirrus that index does not exist and reading it
 * measures our CRTC index decode instead — see vga_regsch.h for the numbers. */
#define VGA_REGSCH_S3 1
#include "vgamset.c"
