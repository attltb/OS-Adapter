#ifndef GUEST_VGA_S3_ACCEL_H
#define GUEST_VGA_S3_ACCEL_H

#include <efi.h>

/* Legacy S3 "Enhanced Commands" (8514/A-derived) engine — see s3_accel.c.
 * Claims the 0x*2E8 I/O ports.  Call only when the active card is an S3;
 * on a Cirrus the ports must stay unclaimed. */
void s3_accel_init(void);

/* §mmio-alias — the same register file addressed as memory, through the old
 * MMIO window at 0xA0000 or the new one above the linear aperture.  `off` is
 * the offset into the window, which IS the port number for everything outside
 * the packed 0x81xx image.  Call only for a card that has this engine: a ViRGE
 * answers the same addresses with its own S3D blitter and streams processor
 * (vbe.c), which this file knows nothing about. */
UINT32 s3_accel_mmio_read(UINT32 off, UINT32 size);
void   s3_accel_mmio_write(UINT32 off, UINT32 value, UINT32 size);

/* §exchange — the register file as a SNAPSHOT PAYLOAD.
 *
 * MIRROR of osa_s3_accel_t (86Box include/86box/osa_snap.h); the two must stay
 * byte-identical and a change to either is a change to the exchange format that
 * has to land on both axes in the same commit.  Both sides _Static_assert the
 * size, so a drift is a build error, not a silently misread payload.
 *
 * Why this needs a block of its own: the file is described by NO index space —
 * not CRTC, not sequencer, not graphics controller, not attribute, not DAC.  So
 * the "replay the register writes" path that rebuilds the rest of the card
 * (DESIGN-86BOX-SNAPSHOT §D4c) has nothing to replay here, and until this
 * existed the whole engine fell outside the payload: a load kept whatever the
 * machine it replaced had left in it.
 *
 * Field-by-field reasoning — including the 86Box accel fields deliberately NOT
 * carried, every one of them dead on a Trio64 — is in that header.  `width` is
 * absent on purpose: both axes re-derive it from CR50/CR31/CR3A, so carrying it
 * would be a second ledger. */
typedef struct __attribute__((packed)) {
    UINT16 subsys_cntl;                   /* 42E8 write latch              */
    UINT8  subsys_stat;                   /* 42E8 read — interrupt status  */
    UINT8  advfunc_cntl;                  /* 4AE8                          */
    UINT16 setup_md;                      /* 46E8                          */
    UINT16 cur_x, cur_y;                  /* 86E8 / 82E8                   */
    UINT16 cur_x2, cur_y2;                /* 86EA / 82EA                   */
    UINT16 cur_x_overflow;
    UINT16 destx_overflow;
    INT16  desty_axstp, desty_axstp2;     /* 8AE8 / 8AEA                   */
    INT16  destx_distp;                   /* 8EE8                          */
    UINT16 x2;                            /* 8EEA                          */
    INT16  err_term, err_term2;           /* 92E8 / 92EA                   */
    INT16  maj_axis_pcnt, maj_axis_pcnt2; /* 96E8 / 96EA                   */
    UINT16 cmd, cmd2;                     /* 9AE8 / 9AEA                   */
    UINT16 short_stroke;                  /* 9EE8                          */
    UINT32 bkgd_color, frgd_color;        /* A2E8 / A6E8                   */
    UINT32 wrt_mask, rd_mask;             /* AAE8 / AEE8                   */
    UINT32 color_cmp;                     /* B2E8                          */
    UINT8  bkgd_mix, frgd_mix;            /* B6E8 / BAE8                   */
    UINT16 multifunc_cntl;                /* BEE8 index latch              */
    UINT16 multifunc[16];                 /* the indexed file itself       */
    UINT16 height;                        /* multifunc[0] shadow           */
    UINT16 read_sel_reg;                  /* BEE8 read-back cursor         */
    UINT8  multifunc_phase;
    UINT8  data_available;
    UINT8  pix_trans[4];                  /* E2E8 image transfer           */

    /* Where the engine is walking.  A CPU-fed blit resumes across many port
     * writes, so this is state exactly as much as the registers are. */
    INT16  sx, sy, cx, cy, dx, dy;
    UINT32 src, dest, pattern;
    UINT8  ssv_state, ssv_dir, ssv_draw;
    UINT8  point_1_updated, point_2_updated;
    INT32  ssv_len;
    INT32  poly_cx, poly_cx2, poly_cy, poly_cy2;
    INT32  poly_dx1, poly_dx2, poly_x;
    UINT32 dat_buf;
    INT32  dat_count;
} s3_accel_snap_t;
_Static_assert(sizeof(s3_accel_snap_t) == 175,
               "S3 accel exchange block layout drift vs 86Box osa_s3_accel_t");

/* Encode / decode the live register file.  Call only for a card that HAS this
 * engine — a ViRGE answers the same addresses with a different register file
 * and would ship 175 bytes that mean nothing (project_s3_two_families_two_files). */
void s3_accel_snap_capture(s3_accel_snap_t *a);
void s3_accel_snap_apply(const s3_accel_snap_t *a);

/* §accdbg — what the engine was last ASKED to do, printed by whoever captures
 * the frame (vga_renddbg_dump), never on change.  Same rule and same reason as
 * §renddbg in render.h: a command executes while the guest is programming the
 * next case, so a line printed at execution time is attributed to the wrong
 * case.  No-op unless RENDDBG is on. */
void s3_accel_dbg_dump(void);

#endif /* GUEST_VGA_S3_ACCEL_H */
