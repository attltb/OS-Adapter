/*
 * Creative CT5880 (Ensoniq AudioPCI 97 family · PCI 1274:5880) — the GA-8IRX's on-board sound
 * (DESIGN-P4-CLASS §7B · S2), with its STAC9708T codec (ac97_codec.c).  Behind the hub bridge at
 * device 0Ah (board_i845.inc · §ga8irx-wire).
 */
#ifndef GUEST_SOUND_CT5880_H
#define GUEST_SOUND_CT5880_H

#include <efi.h>

void    ct5880_init(void);
BOOLEAN ct5880_present(void);
/* machine.c, after the sound cards: the board's cables — CD_IN and the Mic / Line jacks — are the chip's when
 * no Blaster took them (`cables`).  mic_in / line_in = host_audio_in_config's device ("auto" · "none" · ALSA). */
void    ct5880_connect(BOOLEAN cables, const char *mic_in, const char *line_in);
/* cdda.c: the CD input reaches the output through the codec (CD 12h × master 02h) when the cable is ours. */
BOOLEAN ct5880_has_cd(void);
void    ct5880_cd_gain_q16(UINT32 out[2]);

#endif
