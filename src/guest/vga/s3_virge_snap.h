#ifndef S3_VIRGE_SNAP_H
#define S3_VIRGE_SNAP_H

#include <efi.h>

/*
 * ViRGE streams processor + MMIO S3D 2D blitter — snapshot exchange blocks.
 *
 * MIRROR of osa_s3_virge_streams_t / osa_s3_virge_s3d_t in
 * tools/86box/src/src/include/86box/osa_snap.h.  Any change here is a change
 * to the exchange format and must land on BOTH axes in the same commit; the
 * _Static_asserts below and the ones next to those structs hold each other.
 *
 * WHY these need a place of their own.  The 'VGA ' payload core is the
 * ARCHITECTURAL index space (CRTC / SEQ / GDC / ATTR / DAC).  Neither of these
 * two units is in any of them: the streams processor and the S3D engine answer
 * at MMIO, so the load path's "replay the register writes" cannot rebuild them.
 * They ride in the 'VCRD' appendix as values, the same way the Trio64's 8514/A
 * file does — and unlike that file, the streams registers drive the SCAN-OUT
 * directly once CR67[3:2]=11, so losing them across a load misplaces the whole
 * desktop, not just an acceleration.
 *
 * ★They are a DIFFERENT UNIT from the 8514/A file, not a second copy of it.
 *   86Box's ViRGE does not model I/O 0x*2E8 at all (zero references), and our
 *   s3_accel.c does claim those ports on a ViRGE — real silicon has the unit,
 *   but there is no counterpart to exchange with, so the 8514/A block's present
 *   flag stays clear on a ViRGE (project_s3_two_families_two_files).
 *
 * ★LEDGER RULE: carry the REGISTER, let the reader re-derive.  Both axes store
 *   the raw dword and decode at write time, so the decoded halves (pri_w/pri_h,
 *   sec_x/sec_y, ...) are not carried — the apply path runs them back through
 *   the very same write-path helper that produced them.  Three registers are
 *   the exception: 0x81E0/E4/E8 keep no raw copy on EITHER axis, so those are
 *   carried already-decoded and assigned straight across.
 */

#pragma pack(push, 1)
typedef struct {
    UINT32 pri_ctrl;           /* 8180 — primary bpp in [26:24]             */
    UINT32 chroma_ctrl;        /* 8184 — colour key                         */
    UINT32 sec_ctrl;           /* 8190 -> sdif, horizontal DDA accumulator  */
    UINT32 chroma_upper_bound; /* 8194                                      */
    UINT32 sec_filter;         /* 8198 -> k1/k2 horizontal scale            */
    UINT32 blend_ctrl;         /* 81A0 — overlay enable                     */
    UINT32 pri_fb0;            /* 81C0                                      */
    UINT32 pri_fb1;            /* 81C4                                      */
    UINT32 pri_stride;         /* 81C8                                      */
    UINT32 buffer_ctrl;        /* 81CC — [0] primary fb select              */
    UINT32 sec_fb0;            /* 81D0                                      */
    UINT32 sec_fb1;            /* 81D4                                      */
    UINT32 sec_stride;         /* 81D8                                      */
    UINT32 overlay_ctrl;       /* 81DC                                      */
    UINT32 fifo_ctrl;          /* 81EC                                      */
    UINT32 pri_start;          /* 81F0 -> pri_x / pri_y                     */
    UINT32 pri_size;           /* 81F4 -> pri_w / pri_h                     */
    UINT32 sec_start;          /* 81F8 -> sec_x / sec_y                     */
    UINT32 sec_size;           /* 81FC -> sec_w / sec_h                     */
    /* No raw copy exists on either axis — carried decoded, sign extended. */
    INT32  k1_vert_scale;      /* 81E0 */
    INT32  k2_vert_scale;      /* 81E4 */
    INT32  dda_vert_accum;     /* 81E8 */
} s3_virge_streams_snap_t;
#pragma pack(pop)
_Static_assert(sizeof(s3_virge_streams_snap_t) == 88,
               "ViRGE streams block layout drift vs 86Box osa_s3_virge_streams_t");

/* The S3D 2D register file (0xA4xx BitBLT / 0xA8xx line / 0xACxx polygon are
 * three aliases of one file) plus the cursor the running command walks — a
 * CPU-fed blit resumes across many image-port writes, so that cursor is state
 * exactly as much as the registers are.
 *
 * The colour pattern RAM is carried as the THREE per-format views both axes
 * keep, not as one 256-byte RAM: a dword write fills each view at its own
 * indexing, and neither axis stores the underlying bytes.  86Box's fourth view
 * (pattern_32) is not carried — the whole file references it exactly once, at
 * that write; no blit ever reads it (the dead-view case, like the 8514/A
 * file's poly_line_cx). */
#pragma pack(push, 1)
typedef struct {
    UINT32 src_base, dest_base;    /* A4D4 / A4D8                           */
    UINT32 src_str, dest_str;      /* A4E4, low / high half of one register */
    UINT16 clip_l, clip_r;         /* A4DC                                  */
    UINT16 clip_t, clip_b;         /* A4E0                                  */
    UINT32 mono_pat_0, mono_pat_1; /* A4E8 / A4EC                           */
    UINT32 pat_bg_clr, pat_fg_clr; /* A4F0 / A4F4                           */
    UINT32 src_bg_clr, src_fg_clr; /* A4F8 / A4FC                           */
    UINT32 cmd_set;                /* A500                                  */
    UINT16 r_width, r_height;      /* A504 — the origin each row reloads    */
    UINT16 rsrc_x, rsrc_y;         /* A508                                  */
    UINT16 rdest_x, rdest_y;       /* A50C — writing it fires the command   */
    INT32  src_x, src_y;           /* running cursor                        */
    INT32  dest_x, dest_y;
    INT32  w, h;                   /* counts remaining                      */
    UINT32 data_left;              /* partial CPU image dword               */
    INT32  data_left_count;
    UINT8  rop;
    UINT8  reserved[3];
    UINT32 pattern_8[64];
    UINT32 pattern_16[64];
    UINT32 pattern_24[64];
} s3_virge_s3d_snap_t;
#pragma pack(pop)
_Static_assert(sizeof(s3_virge_s3d_snap_t) == 868,
               "ViRGE S3D block layout drift vs 86Box osa_s3_virge_s3d_t");

/* ★The 86Box-only tail: the 2D LINE / POLYGON edge walkers.
 *
 * The reference implements S3D commands 3 (LINE) and 5 (POLY) and keeps their
 * walker state in the same register file; we execute only BITBLT and RECTFILL
 * and do not even DECODE those registers (a guest write is dropped, a read
 * answers all-ones).  That is a gap in our engine, not a chip-scope absence —
 * recorded as a ratchet item and deliberately NOT closed here, because closing
 * it means implementing two drawing commands, which is a device change and not
 * a snapshot one.
 *
 * We still give the block a place so the reference stays lossless across its
 * own save/load, guarded by its own valid flag.  When WE write the payload the
 * flag is clear, and the reader is expected to TEAR THE WALKERS DOWN rather
 * than keep its own: leaving them is how a restored machine ends up finishing
 * a line segment that belonged to the machine it replaced. */
#pragma pack(push, 1)
typedef struct {
    INT32  lxend0, lxend1;   /* A96C */
    INT32  ldx;              /* A970 — x slope, 20 fractional bits */
    UINT32 lxstart, lystart; /* A974 / A978 */
    INT32  lycnt;            /* A97C[10:0] */
    INT32  line_dir;         /* A97C[31] */
    UINT32 prdx, prxstart;   /* AD68 / AD6C — right edge walker */
    UINT32 pldx, plxstart;   /* AD70 / AD74 — left edge walker  */
    UINT32 pystart, pycnt;   /* AD78 / AD7C */
    UINT32 dest_l, dest_r;   /* walking left/right bounds */
} s3_virge_s3d_ext_snap_t;
#pragma pack(pop)
_Static_assert(sizeof(s3_virge_s3d_ext_snap_t) == 60,
               "ViRGE S3D line/poly block layout drift");

/* Encode / decode the live units.  Call only for a ViRGE — vbe.c owns both
 * register files.  `apply` runs every carried register back through the SAME
 * write-path helper the guest's MMIO writes use, so no derived field can be
 * produced by a second, drifting formula. */
void s3_virge_snap_capture(s3_virge_streams_snap_t *st, s3_virge_s3d_snap_t *d);
void s3_virge_snap_apply(const s3_virge_streams_snap_t *st,
                         const s3_virge_s3d_snap_t *d);

#endif /* S3_VIRGE_SNAP_H */
