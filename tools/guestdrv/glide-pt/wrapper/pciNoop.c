#include <stdint.h>
#define PT_CALL __stdcall
void PT_CALL pciClose(void) { }
void PT_CALL pciDeviceExists(uint32_t arg0) { }
void PT_CALL pciFindCard(uint32_t arg0, uint32_t arg1, uint32_t arg2) { }
void PT_CALL pciFindCardMulti(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) { }
void PT_CALL pciFindFreeMTRR(uint32_t arg0) { }
void PT_CALL pciFindMTRRMatch(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) { }
void PT_CALL pciGetConfigData(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4) { }
void PT_CALL pciMapCard(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4) { }
void PT_CALL pciMapCardMulti(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4, uint32_t arg5) { }
void PT_CALL pciMapPhysicalToLinear(uint32_t arg0, uint32_t arg1, uint32_t arg2) { }
void PT_CALL pciOpen(void) { }
void PT_CALL pciSetConfigData(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4) { }
void PT_CALL pciSetMTRR(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) { }
void PT_CALL pciUnmapPhysical(uint32_t arg0, uint32_t arg1) { }
