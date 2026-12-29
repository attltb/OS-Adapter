#ifndef CRC32_H
#define CRC32_H

#include <efi.h>

/*
 * Standard CRC-32 (polynomial 0xEDB88320, reflected).  Used by GPT
 * header_crc32 / partition_entry_crc32 fields and other Ethernet-style
 * checksums.  Byte-at-a-time implementation — small, no lookup table,
 * adequate for the volumes we checksum (GPT headers + 16 KB entry array).
 */

UINT32 crc32_compute(const void *buf, UINTN len);

#endif /* CRC32_H */
