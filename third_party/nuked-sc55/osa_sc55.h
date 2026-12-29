/* OS Adapter's seam to Nuked SC-55 — see README.OSA. */
#ifndef OSA_SC55_H
#define OSA_SC55_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#else
#include <stdbool.h>
#endif
/* Load a ROM set and reset the module.  post() gets each output sample, 16-bit scale, on the
 * thread calling SC55_Step. */
bool     SC55_Load(const char *dir, bool mk2, void (*post)(int l, int r));
void     SC55_Step(void);               /* one MCU instruction */
int      SC55_Rate(void);               /* post() calls per second */
unsigned SC55_UartPending(void);
uint64_t SC55_Cycles(void);             /* the MCU's 24 MHz cycle count */
#ifdef __cplusplus
}
#endif
#ifdef __cplusplus
extern "C"
#endif
void MCU_PostUART(uint8_t data);
#endif
