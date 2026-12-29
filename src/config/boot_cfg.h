#ifndef FS_BOOT_CFG_H
#define FS_BOOT_CFG_H

#include <efi.h>

/*
 * Boot-time user preferences: priority order, timeout.
 *
 * Stored as a text INI file at /BOOT.INI on the metadata FAT partition.
 * Unlike topology (structure) this is user preference — think "BIOS
 * Setup → Boot menu" rather than "motherboard wiring."
 *
 * Authority model:
 *   Experiment ini (CLI-side) seeds /BOOT.INI at image build time via
 *   make-machine-dir.sh.  At runtime the image is authoritative — the
 *   hypervisor never re-reads the experiment ini for this purpose.
 *   Post-build mutations live entirely inside the image.
 *
 *   This matches the overall build-time / run-time split: the
 *   experiment ini is a creation spec, the disk image is the persistent
 *   state.  Re-running an already-built image does not re-seed.
 */

#define BOOT_CFG_MAX_ENTRIES  8     /* matches historic BOOT_ORDER_MAX */
#define BOOT_CFG_END          0xFF  /* end-of-list sentinel in priority[] */

typedef struct {
    UINT8  priority[BOOT_CFG_MAX_ENTRIES];
    UINT8  priority_count;    /* how many entries before BOOT_CFG_END */
    UINT8  timeout;           /* seconds before auto-boot (0 = no wait) */
} boot_cfg_t;

/* Baseline — target HDD (0x80) only.  Called before INI override. */
void boot_cfg_set_defaults(boot_cfg_t *c);

/* Bare-metal /BOOT.INI read diagnostics (boot_cfg.c) — what the last load_path
 * actually got back from meta_read_file.  Displayed on-screen by vc.c's dwell
 * since serial is unreachable on real hardware. */
extern UINT64 g_bootcfg_rd_st;    /* status (0 = success) */
extern UINT64 g_bootcfg_rd_n;     /* bytes read */
extern UINT64 g_bootcfg_rd_head;  /* first 8 bytes ("; /BOOT." = 0x3B202F424F4F542E) */

/* Load /BOOT.INI into `c`.  Missing file returns EFI_SUCCESS with
 * defaults applied.  Malformed INI returns EFI_INVALID_PARAMETER and
 * `c` contents are unspecified. */
EFI_STATUS boot_cfg_load(boot_cfg_t *c);

/* Write `c` to /BOOT.INI as text.  Used by Setup Save & Exit. */
EFI_STATUS boot_cfg_save(const boot_cfg_t *c);

/* Singleton accessor — the config loaded by boot_cfg_init().  Returns
 * NULL if boot_cfg_init was not called. */
const boot_cfg_t *boot_cfg_get(void);

/* Whole-struct sync into singleton — Setup 의 live 편집 모델 (RTC 컨벤션)
 * 의 boot_cfg 측 mutator.  disk 쓰기는 안 함 — Save & Exit 의 boot_cfg_save
 * 가 담당. */
EFI_STATUS boot_cfg_set_live(const boot_cfg_t *src);

/* Convenience: load into the singleton.  Call once at boot, after
 * meta_mount() and before fw_cfg_init (which consumes the priority
 * list to build SeaBIOS's bootorder file). */
EFI_STATUS boot_cfg_init(void);

/* Factory snapshot — install-time copy of the boot config, written
 * to /BOOT.DEFAULTS.INI by make-machine-dir.sh and never modified at
 * runtime.  Lazy-loaded on first call.  Returns NULL if the file is
 * missing (legacy / dev install) or unparseable; caller falls back
 * to boot_cfg_set_defaults() in that case. */
const boot_cfg_t *boot_cfg_factory_get(void);

#endif /* FS_BOOT_CFG_H */
