#ifndef METADATA_H
#define METADATA_H

#include <efi.h>

/* ================================================================== */
/* Metadata partition layout                                           */
/*                                                                     */
/* The metadata partition is a public FAT volume (Microsoft Basic Data  */
/* type, GPT name "OS Adapter_Meta", FAT label "OS Adapter") — the      */
/* kernel and external OS file managers mount it like any FAT volume    */
/* (DESIGN-META-KERNEL-FS.md).  Detection is by GPT name.               */
/*                                                                     */
/* File layout inside the FAT volume:                                  */
/*                                                                     */
/*   /CMOS.BIN                 cmos_data_t  (512 B, fixed)             */
/*   /BOOT.INI                 boot preferences (text; see boot_cfg.h) */
/*   /TOPOLOGY.INI             disk topology (text; see topology.h)    */
/*   /README.TXT               human-readable description              */
/*   /SNAPSHOT/QUICK.SNP       Quick Save (slot 0)                     */
/*   /SNAPSHOT/<name>.SNP      a named snapshot (§snap-name)           */
/*   ... up to SNAPSHOT_MAX_SLOTS                                       */
/*   /SCREENSHOT/SHOTnnn.PNG   screenshots (created on demand)          */
/* ================================================================== */

/* Canonical file paths inside the metadata volume.  Text-format files
 * (BOOT.INI, TOPOLOGY.INI) have their paths baked into their owning
 * modules (fs/boot_cfg.c, fs/topology.c) since they are not addressed
 * from elsewhere. */
#define META_PATH_CMOS       "/CMOS.BIN"
/* NVRAM for the `system_bios = real` axis.  A SEPARATE file, not a variant of
 * the one above: a period BIOS's CMOS layout is its own (Award keeps its Setup
 * in the same offsets our SeaBIOS-axis seeder uses for boot flags and derived
 * memory sizes), so the two images are not interchangeable — restoring either
 * one into the other axis hands that firmware a layout it did not author.
 * They must not share a path because a real-BIOS ini and its SeaBIOS twin
 * deliberately share ONE disk (`installed-cirrus.ini` / `-realbios.ini` differ
 * by a single line), so both axes reach the same metadata volume.  Measured
 * 2026-08-10: the shared /CMOS.BIN held our SeaBIOS-axis CMOS (0x40-0x7F all
 * zero, 0x3C = 0x01 = cmos_init's Award-order default, checksum 0x0100 against
 * a computed 0x04A3) and the Award ROM correctly rejected it — "CMOS checksum
 * error" + F1 on every boot of the real-BIOS axis. */
#define META_PATH_CMOS_REAL  "/CMOSREAL.BIN"
#define META_PATH_SNAPSHOT   "/SNAPSHOT"

/* ================================================================== */
/* CMOS data (sector 1)                                                */
/* ================================================================== */

#define CMOS_MAGIC   0x534F4D43  /* 'CMOS' */
#define CMOS_VERSION 2  /* v2 added rtc_offset_secs (battery-backed RTC) */

#define CMOS_STD_SIZE  128  /* Standard CMOS (ports 0x70-0x7F) */
#define CMOS_EXT_SIZE  128  /* Extended CMOS (ports 0x72-0x73) */

typedef struct __attribute__((packed)) {
    UINT32 magic;          /* CMOS_MAGIC */
    UINT16 version;        /* CMOS_VERSION */
    UINT8  standard[CMOS_STD_SIZE];   /* Standard CMOS registers */
    UINT8  extended[CMOS_EXT_SIZE];   /* Extended CMOS registers */
    /* RTC battery-backup model (v2+): vCMOS wall time = host wall time +
     * rtc_offset_secs.  Persisting only the offset means the virtual RTC
     * "ticks while powered off" (because host RTC keeps moving) without
     * needing periodic disk writes — natural battery-backed semantics.   */
    INT64  rtc_offset_secs;
    UINT8  reserved[242];
} cmos_data_t;

/* ================================================================== */
/* Snapshot system                                                     */
/*                                                                     */
/* On-disk format and per-device serialization live in tools/snapshot.*/
/* — see tools/snapshot.h for the v2 layout and registration API.      */
/* This header only owns the metadata path constant.                   */
/* ================================================================== */

/* ================================================================== */
/* Compile-time sanity checks                                          */
/* ================================================================== */

_Static_assert(sizeof(cmos_data_t) == 512, "CMOS data must be 512 bytes");

#endif /* METADATA_H */
