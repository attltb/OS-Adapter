/* mesapt_shadow.h — OSA §bo-shadow: buffer contents kept in our memory (mesapt_shadow.c).  GPL-2.0-or-later */
#ifndef MESAPT_SHADOW_H
#define MESAPT_SHADOW_H
#include <stdint.h>
void bsh_reset(void);
void bsh_off(const char *why);
void bsh_call(int FEnum, const uint32_t *arg, const uintptr_t *parg, const uint32_t *names);
int  bsh_fill(uint32_t target, uint8_t *dst, uint32_t from, uint32_t len, uint32_t acc);
void bsh_flush(uint32_t target, const uint8_t *src, uint32_t pos, uint32_t len);
void bsh_lost(uint32_t target);
void bsh_slotted(uint32_t target);
int  bsh_class(uint32_t acc);
#endif
