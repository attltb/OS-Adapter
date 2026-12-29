#ifndef ATA_SPEC_H
#define ATA_SPEC_H

/*
 * ATA/IDE hardware register specification.
 *
 * Pure constants only — no functions, no framework dependencies.
 * Include this from both guest device emulation and guest BIOS code.
 */

/* ================================================================== */
/* I/O port base addresses                                             */
/* ================================================================== */

#define PORT_ATA1_CMD_BASE          0x01F0  /* Primary IDE command */
#define PORT_ATA2_CMD_BASE          0x0170  /* Secondary IDE command */
#define PORT_ATA1_CTRL_BASE         0x03F6  /* Primary IDE control */
#define PORT_ATA2_CTRL_BASE         0x0376  /* Secondary IDE control */

/* Convenience aliases */
#define ATA_PRIMARY_BASE            PORT_ATA1_CMD_BASE
#define ATA_PRIMARY_CTRL            PORT_ATA1_CTRL_BASE
#define ATA_SECONDARY_BASE          PORT_ATA2_CMD_BASE
#define ATA_SECONDARY_CTRL          PORT_ATA2_CTRL_BASE

/* ================================================================== */
/* Register offsets from command base                                   */
/* ================================================================== */

#define ATA_REG_DATA                0       /* Data (16-bit PIO) */
#define ATA_REG_ERROR               1       /* Error (read) / Features (write) */
#define ATA_REG_NSECT               2       /* Sector Count */
#define ATA_REG_LBAL                3       /* LBA Low / Sector Number */
#define ATA_REG_LBAM                4       /* LBA Mid / Cylinder Low */
#define ATA_REG_LBAH                5       /* LBA High / Cylinder High */
#define ATA_REG_DEVICE              6       /* Device/Head */
#define ATA_REG_STATUS              7       /* Status (read) / Command (write) */

/* Device control register offset from control base */
#define ATA_REG_DEVCTL              0       /* Device Control / Alt Status */

/* ================================================================== */
/* Status register bits                                                */
/* ================================================================== */

#define ATA_STAT_ERR                0x01
#define ATA_STAT_DRQ                0x08
#define ATA_STAT_SKC                0x10
#define ATA_STAT_DF                 0x20
#define ATA_STAT_DRDY               0x40
#define ATA_STAT_BSY                0x80

/* Error register — ABRT: command aborted */
#define ATA_ERR_ABRT                0x04

/* ================================================================== */
/* Commands                                                            */
/* ================================================================== */

#define ATA_CMD_DEVICE_RESET        0x08    /* DEVICE RESET — mandatory on PACKET devices */
#define ATA_CMD_RECALIBRATE         0x10    /* 0x11-0x1F: obsolete aliases, same command */
#define ATA_CMD_SEEK                0x70    /* 0x71-0x7F: obsolete aliases, same command */
#define ATA_CMD_VERIFY              0x40    /* READ VERIFY SECTORS — READ without the data transfer */
#define ATA_CMD_VERIFY_ONCE         0x41    /* deprecated no-retry twin; identical behaviour */
#define ATA_CMD_DIAGNOSTIC          0x90    /* EXECUTE DEVICE DIAGNOSTIC — channel-wide, Error = diagnostic code */
#define ATA_CMD_READ_PIO            0x20
#define ATA_CMD_WRITE_PIO           0x30
#define ATA_CMD_READ_EXT            0x24
#define ATA_CMD_WRITE_EXT           0x34
#define ATA_CMD_IDENTIFY            0xEC
#define ATA_CMD_IDENTIFY_PACKET     0xA1    /* IDENTIFY PACKET DEVICE (ATAPI) */
#define ATA_CMD_INIT_DEV_PARAMS     0x91
#define ATA_CMD_READ_DMA            0xC8
#define ATA_CMD_WRITE_DMA           0xCA
#define ATA_CMD_READ_MULTIPLE       0xC4
#define ATA_CMD_WRITE_MULTIPLE      0xC5
#define ATA_CMD_SET_MULTIPLE        0xC6
#define ATA_CMD_PACKET              0xA0    /* ATAPI PACKET command */
#define ATA_CMD_CACHE_FLUSH         0xE7
#define ATA_CMD_SET_FEATURES        0xEF

/* 전원관리 — ATA-4 §8.20~8.24.  캐시도 스핀다운도 모델링하지 않지만 **mandatory**
 * 라 abort 하면 안 된다.  실측 2026-08-17: 핸들러가 없어 실 Award BIOS 의 0xE3 에
 * 우리가 0x51(ERR)로 답하고 있었다 — 오라클은 0x50. */
#define ATA_CMD_STANDBY_IMMEDIATE   0xE0
#define ATA_CMD_IDLE_IMMEDIATE      0xE1
#define ATA_CMD_STANDBY             0xE2
#define ATA_CMD_IDLE                0xE3

/* ================================================================== */
/* ATAPI (PACKET) command bytes                                        */
/* ================================================================== */

#define ATAPI_CMD_TEST_UNIT_READY    0x00
#define ATAPI_CMD_REQUEST_SENSE      0x03
#define ATAPI_CMD_INQUIRY            0x12
#define ATAPI_CMD_START_STOP_UNIT    0x1B
#define ATAPI_CMD_PREVENT_ALLOW      0x1E
#define ATAPI_CMD_READ_CAPACITY      0x25
#define ATAPI_CMD_READ_10            0x28
#define ATAPI_CMD_SEEK               0x2B
#define ATAPI_CMD_READ_SUBCHANNEL    0x42
#define ATAPI_CMD_PLAY_AUDIO_10      0x45
#define ATAPI_CMD_PLAY_AUDIO_MSF     0x47
#define ATAPI_CMD_PAUSE_RESUME       0x4B
#define ATAPI_CMD_STOP_PLAY_SCAN     0x4E
#define ATAPI_CMD_READ_TOC           0x43
#define ATAPI_CMD_MODE_SENSE_6       0x1A
#define ATAPI_CMD_MODE_SENSE_10      0x5A
#define ATAPI_CMD_MODE_SELECT_6      0x15
#define ATAPI_CMD_MODE_SELECT_10     0x55
#define ATAPI_CMD_PLAY_AUDIO_12      0xA5
#define ATAPI_CMD_READ_12            0xA8
#define ATAPI_CMD_READ_CD            0xBE
#define ATAPI_CMD_MECHANISM_STATUS   0xBD
#define ATAPI_CMD_READ_DISC_INFO     0x51

/* ATAPI Sense keys */
#define ATAPI_SENSE_NONE             0x00
#define ATAPI_SENSE_NOT_READY        0x02
#define ATAPI_SENSE_MEDIUM_ERROR     0x03
#define ATAPI_SENSE_ILLEGAL_REQUEST  0x05
#define ATAPI_SENSE_UNIT_ATTENTION   0x06

/* ATAPI ASC (Additional Sense Code) */
/* A data sector the drive could not correct (its EDC still fails after ECC). */
#define ATAPI_ASC_UNRECOVERED_READ   0x11
#define ATAPI_ASC_ILLEGAL_OPCODE     0x20
#define ATAPI_ASC_LBA_OUT_OF_RANGE   0x21
#define ATAPI_ASC_INV_FIELD_IN_CDB   0x24
#define ATAPI_ASC_INV_FIELD_IN_PARAM_LIST 0x26
#define ATAPI_ASC_MEDIUM_CHANGED     0x28
#define ATAPI_ASC_SAVING_NOT_SUPPORTED 0x39
#define ATAPI_ASC_MEDIUM_NOT_PRESENT 0x3A
/* PLAY AUDIO aimed at a track whose TOC control bits say "data".  MMC gives
 * this its own ASC rather than folding it into INVALID FIELD IN CDB: the CDB
 * is well-formed, the *medium* is what refuses.  MSCDEX/MCI use the
 * distinction to tell "bad request" from "not an audio disc". */
#define ATAPI_ASC_ILLEGAL_MODE_FOR_TRACK 0x64
/* ASC 00 + ASCQ: audio play status, which 86Box scsi_cdrom_request_sense
 * reports through REQUEST SENSE while a play is on (or has completed). */
#define ATAPI_ASC_AUDIO_PLAY_OPERATION        0x00
#define ATAPI_ASCQ_AUDIO_PLAY_IN_PROGRESS     0x11
#define ATAPI_ASCQ_AUDIO_PLAY_PAUSED          0x12
#define ATAPI_ASCQ_AUDIO_PLAY_COMPLETED       0x13

/* ATAPI packet size */
#define ATAPI_PACKET_SIZE            12

/* CD sector size */
#define CD_SECTOR_SIZE               2048

/* ================================================================== */
/* Device control bits                                                 */
/* ================================================================== */

#define ATA_DEVCTL_NIEN             0x02    /* Disable interrupts */
#define ATA_DEVCTL_SRST             0x04    /* Software reset */

#endif /* ATA_SPEC_H */
