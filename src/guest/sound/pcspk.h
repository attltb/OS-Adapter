#ifndef PCSPK_H
#define PCSPK_H

#include <efi.h>

/*
 * pcspk.h — PC speaker (PIT CH2 + port 0x61 bits 0/1) emulation.
 *
 * Two backends are selectable from /SETUP.INI [audio] pcspk_backend:
 *
 *   PCSPK_BACKEND_HOST_PIT
 *     CH2 control / data + port 0x61 writes are forwarded to the host
 *     8254 hardware unchanged.  Audible only on machines with a real
 *     physical PC speaker (rare on modern laptops / nested QEMU).
 *
 *   PCSPK_BACKEND_AUDIO_MIXER
 *     We track CH2 mode/access/reload + port 0x61 bits in software and
 *     register an audio_register_source callback that synthesises a
 *     square wave at PIT_FREQ / reload through the same audio path
 *     SB16 / OPL3 use.  Default — works wherever audio works.
 *
 * Disabled (pcspk_enabled = FALSE) drops every write and reads return
 * a quiescent value; neither host hardware nor the audio mixer sees
 * anything.
 *
 * Routing: pit.c port 0x42 / 0x43 (ch=2) / 0x61 handlers delegate to
 * pcspk_pit_ch2_data / pcspk_pit_ch2_ctrl / pcspk_port61_*.
 */

typedef enum {
    PCSPK_BACKEND_HOST_PIT     = 0,
    PCSPK_BACKEND_AUDIO_MIXER  = 1,
} pcspk_backend_t;

void pcspk_init(BOOLEAN enabled, pcspk_backend_t backend);

void  pcspk_pit_ch2_ctrl (UINT8 val);   /* port 0x43 with ch=2 (mode/latch) */
void  pcspk_pit_ch2_data (UINT8 val);   /* port 0x42 write (count load) */
UINT8 pcspk_pit_ch2_count_read (void);  /* port 0x42 read (latched/live counter) */
void  pcspk_port61_write (UINT8 val);   /* port 0x61 */
UINT8 pcspk_port61_read  (void);        /* port 0x61 */

/*
 * Snapshot bridge — §pcspk-snap.
 *
 * The 8254 payload lives in pit.c (§pit-snap-8254) because the format
 * describes THE CHIP, all three counters.  Counter 2 is modelled here,
 * not there, so pit.c reaches it through these two calls.  Port 0x61 is
 * not an 8254 register, but it is what drives counter 2's GATE and the
 * speaker's audio-drive enable, so it rides in the same payload — there
 * is nowhere else for it, on either axis.
 *
 * Why this exists at all: without it a snapshot load left the speaker in
 * whatever state the PRE-LOAD guest had programmed.  Loading a snapshot
 * on top of a title that was mid-note left the tone gated on with nobody
 * to turn it off (2026-08-08 user report: Doom2 snapshot loaded while
 * Keen1 was playing → a beep that never stops).
 */
typedef struct {
    UINT8  access;          /* 82C54 RW field: 1=LSB 2=MSB 3=LSB/MSB */
    UINT8  mode;            /* counter mode 0..5 */
    UINT8  wr_phase;        /* next write is the high byte (access==3) */
    UINT8  rd_phase;        /* next read is the high byte (access==3) */
    UINT8  wr_latch_lo;     /* low byte staged during an access==3 write */
    UINT8  latched;         /* a latch command is pending readout */
    UINT8  out;             /* OUT pin level (port 0x61 bit 5) */
    UINT8  port61;          /* the 0x61 latch — bit0 gate, bit1 drive enable */
    UINT8  awaiting_count;  /* control word written, initial count not yet —
                               8254 stops the counter here but KEEPS its count
                               register, so a 0x42 read still returns the old
                               value (pit_snap_ctr_t carries this as
                               ctr[2].awaiting_count). */
    UINT16 latched_value;
    UINT16 reload;          /* programmed divisor; 0 means 65536 */
    UINT16 count;           /* live downcounter — what a 0x42 read returns */
} pcspk_snap_t;

void pcspk_snap_save (pcspk_snap_t *out);
void pcspk_snap_load (const pcspk_snap_t *in);
void pcspk_ch2_sync  (const pcspk_snap_t *in);   /* §kirq — counter 2 state from the kernel, no 61h replay */

#endif /* PCSPK_H */
