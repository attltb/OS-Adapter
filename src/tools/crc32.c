#include "tools/crc32.h"

UINT32 crc32_compute(const void *buf, UINTN len)
{
    const UINT8 *p = (const UINT8 *)buf;
    UINT32 crc = 0xFFFFFFFFu;

    for (UINTN i = 0; i < len; i++) {
        UINT8 d = p[i];
        for (UINT8 b = 1; b; b <<= 1) {
            crc ^= (d & b) ? 1u : 0u;
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
        }
    }

    return ~crc;
}
