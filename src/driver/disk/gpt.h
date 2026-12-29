#ifndef GPT_H
#define GPT_H

#include <efi.h>

/* ================================================================== */
/* GPT on-disk structures                                              */
/* ================================================================== */

#define GPT_SIGNATURE  0x5452415020494645ULL  /* "EFI PART" */

/* Protective MBR: partition type 0xEE indicates GPT */
#define MBR_TYPE_GPT_PROTECTIVE  0xEE

typedef struct __attribute__((packed)) {
    UINT64 signature;          /* GPT_SIGNATURE */
    UINT32 revision;
    UINT32 header_size;        /* Usually 92 */
    UINT32 header_crc32;
    UINT32 reserved;
    UINT64 my_lba;
    UINT64 alternate_lba;
    UINT64 first_usable_lba;
    UINT64 last_usable_lba;
    UINT8  disk_guid[16];
    UINT64 partition_entry_lba;
    UINT32 num_partition_entries;
    UINT32 partition_entry_size; /* Usually 128 */
    UINT32 partition_entry_crc32;
    /* Rest of sector is reserved/zero */
} gpt_header_t;

typedef struct __attribute__((packed)) {
    UINT8  type_guid[16];
    UINT8  unique_guid[16];
    UINT64 starting_lba;
    UINT64 ending_lba;
    UINT64 attributes;
    UINT16 name[36];           /* UTF-16LE partition name */
} gpt_entry_t;

_Static_assert(sizeof(gpt_entry_t) == 128, "GPT entry must be 128 bytes");

/* OS Adapter META partition GPT name — the canonical detection discriminator.
 * META's GPT *type* is now the generic Microsoft Basic Data (so the kernel and
 * external OSes mount it like any FAT volume — DESIGN-META-KERNEL-FS.md), which
 * can't identify it, so we match this unique partition NAME instead. */
#define OS_ADAPTER_META_GPT_NAME "OS Adapter_Meta"

/* OS Adapter Data partition (exFAT) — where the guest disk image files live on
 * the appliance (docs/platform/DESIGN-GUEST-DISK.md).  Kept out of the picker. */
#define OS_ADAPTER_DATA_GPT_NAME "OS Adapter_Data"

/* TRUE iff the GPT entry's UTF-16LE name equals the ASCII string s. */
static inline BOOLEAN gpt_entry_name_eq(const gpt_entry_t *e, const char *s)
{
    for (int i = 0; i < 36; i++) {
        UINT16 c = (UINT16)(UINT8)s[i];          /* ASCII → UTF-16LE */
        if (e->name[i] != c) return FALSE;
        if (c == 0) return TRUE;                 /* both terminated here */
    }
    return TRUE;                                 /* full 36 chars matched */
}

#endif /* GPT_H */
