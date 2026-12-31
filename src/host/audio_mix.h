#ifndef HOST_AUDIO_MIX_H
#define HOST_AUDIO_MIX_H
/*
 * host/audio_mix.h — §multi on bare metal: several machines, one sound card (docs/host/DESIGN-MULTI-MACHINE.md §5.3).
 *
 * There is no sound server: a playback device opens once.  The first machine that opens it plays on it; the next one gets
 * EBUSY and joins — its sound goes into a ring here, and the one that has the device adds it to what it writes.  When
 * that one ends, a joined machine finds its ring not taken from any more and opens the device itself (alsa.c).
 */
#include <efi.h>

BOOLEAN mix_join(int key);                                 /* key = card << 8 | device.  FALSE = nobody of ours plays there */
void    mix_leave(void);
UINT32  mix_put(const INT16 *lr, UINT32 frames, UINT32 cap);   /* the joined one; how many went in (cap = the most it keeps) */
UINT32  mix_queued(void);
void    mix_drop(void);                                    /* what is queued */
void    mix_have(int key);                                 /* this program has that device now (-1 = none) */
void    mix_add(int key, INT16 *lr, UINT32 frames);        /* … and adds the others' sound to its own */
#endif
