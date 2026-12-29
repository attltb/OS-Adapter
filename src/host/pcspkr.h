#ifndef HOST_PCSPKR_H
#define HOST_PCSPKR_H

/* This computer's own PC speaker via the Linux input layer (EV_SND / SND_TONE).
 * See pcspkr.c.  Both are cheap after the first call (the device is looked up
 * once and kept open). */
int  host_pcspkr_present(void);        /* 1 = there is one we may write to */
void host_pcspkr_tone(unsigned hz);    /* 0 = silence */

#endif
