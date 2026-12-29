#ifndef UI_MANAGER_CREATE_H
#define UI_MANAGER_CREATE_H

#include <efi.h>

/*
 * manager_create.h — what OS Adapter Manager's New Machine wizard does to the
 * install folder (DESIGN-INSTALL-LAYOUT.md stage 4).  No UI here.
 *
 *   machines/<name>/SETUP.INI      [system] ram · board · CPU, [devices] (devcfg)
 *   machines/<name>/TOPOLOGY.INI   C: = a pool image or a passthrough disk (else defaults)
 *   machines/<name>/MACHINE.INI    [machine] id (new) · [manager] boot_menu
 *   disks/<image>                  the shared pool (DESIGN-INSTALL-LAYOUT.md): the new C:
 *                                  image, sparse of the chosen size, or FreeDOS (below)
 *   boot/grub/machines.cfg         rewritten so the machine is a GRUB entry
 *
 * «Install FreeDOS» (2026-11-18 user): C.IMG starts as the ready-to-use FreeDOS
 * disk (boot/FREEDOS/FDOS14.OSAD — tools/stage-freedos.sh), its C: made for the chosen
 * size, and FDAUTO.BAT's BLASTER line is set to the machine's sound card.
 */

#define MGR_NAME_MAX 40

typedef enum { MGR_DISK_NONE, MGR_DISK_IMAGE, MGR_DISK_PASS } mgr_disk_kind_t;

typedef enum { MGR_MEDIA_NONE = 0, MGR_MEDIA_CD, MGR_MEDIA_FLOPPY } mgr_media_kind_t;

typedef struct {
    char            name[MGR_NAME_MAX + 1];
    UINT8           mclass;         /* devspec_mclasses index — the kind of computer (its board · CPU) */
    UINT32          ram_mb;
    UINT8           video_dev;      /* devspec_dev_id_t of the 2D card */
    UINT8           sound_dev;      /* devspec_dev_id_t, DEV_NONE = no sound card */
    UINT8           addon_dev;      /* devspec_dev_id_t of the 3D add-on, DEV_NONE = none */
    UINT8           nic_dev;        /* devspec_dev_id_t of the network adapter, DEV_NONE = none */
    UINT16          clock_year;     /* §class-clock — the year its clock starts in · 0 = the current time */
    BOOLEAN         paravirt;       /* §nm-pv — «Paravirtual Devices = Yes»: Machine ▶ Board & BIOS ▶ VirtIO on */
    char            size_txt[16];   /* §disk-sizes — New Machine's «Other size...» field */
    mgr_disk_kind_t disk;
    UINT32          disk_mb;        /* MGR_DISK_IMAGE */
    char            disk_name[65];  /* MGR_DISK_IMAGE: its name in the pool ("" = <name>-C.IMG) */
    BOOLEAN         freedos;        /* MGR_DISK_IMAGE: start from the FreeDOS disk */
    INT32           pass_hd;        /* MGR_DISK_PASS: host_disk index */
    /* §os-preset — «Installation Media»: an image of the user's in the first CD drive or floppy A:, and the
     * machine boots from that drive first (BOOT.INI).  ref = a volume ref (pool: · gpt: · mbr: — fs/volume_ref.h). */
    mgr_media_kind_t media;
    char            media_ref[512];
} mgr_new_t;

/* May `name` be a new machine here?  FALSE + a one-line reason in why.  A name is a
 * folder name on NTFS/exFAT/ext4 and a GRUB menu title / kernel argument, so it is
 * printable ASCII without / \ : * ? " < > | $ ` and no leading/trailing space or dot. */
BOOLEAN mgr_name_ok(const char *install, const char *name, char *why, UINTN cap);
/* Same, for renaming `except` to `name` (a change of case only is allowed). */
BOOLEAN mgr_name_ok_except(const char *install, const char *name, const char *except, char *why, UINTN cap);

/* The smallest disk New Machine can put FreeDOS on, in bytes; 0 = FreeDOS is not staged. */
UINT64 mgr_freedos_bytes(void);

/* Make the machine folder (and rewrite machines.cfg).  On failure the half-made
 * folder is removed and err says what went wrong. */
EFI_STATUS mgr_create(const char *install, const mgr_new_t *n, char *err, UINTN cap);

/* On a worker thread (§create-busy · §image-fill): the machine, or one empty disk image of `mb` MB in `dir` (the disk
 * pool), named `name` (checked by mgr_disk_name_ok — `.IMG` added when no extension · name_out = the final name; a taken
 * one is refused).  On a volume without holes (exFAT · NTFS · FAT) the image is filled with zeros, which takes as long
 * as writing all of it.  One at a time.  poll: TRUE once, when it has ended, with how. */
EFI_STATUS mgr_create_start(const char *install, const mgr_new_t *n, char *err, UINTN cap);
EFI_STATUS mgr_new_disk_start(const char *dir, UINT32 mb, const char *name, char *name_out, UINTN cap, char *err, UINTN errcap);
BOOLEAN    mgr_create_poll(EFI_STATUS *st, char *err, UINTN cap);
BOOLEAN    mgr_create_progress(char *out, UINTN cap);    /* «37 %, about 12 min left» · FALSE = not filling */
void       mgr_create_cancel(void);                      /* while filling; poll then says so */
void       mgr_drop_half_images(const char *install);    /* at the appliance's start: what a power cut left */

/* boot/grub/machines.cfg from the machines/ folders: the header and the Manager
 * entry kept as they are, one entry per machine with the Manager's kernel line +
 * osa.machine.  No file (a dev-box install folder) = nothing to do. */
EFI_STATUS mgr_write_machines_cfg(const char *install);

/* §mach-order — the user's order of the machines (config/machine_order.h).
 *   load  = the order file's text into out ("" = none: by name) — machine_order_cmp takes it
 *   save  = these machines, in this order; machines.cfg rewritten */
#define    MGR_ORDER_CAP 32768u
void       mgr_order_load(const char *install, char *out, UINTN cap);
EFI_STATUS mgr_order_save(const char *install, const char *const *names, UINTN n);

/* The per-machine menu (each rewrites machines.cfg):
 *   hidden  = not a GRUB entry; the Manager still lists and starts it.  Kept in the
 *             machine folder's MACHINE.INI ([manager] boot_menu = hidden), so it
 *             travels with a rename.
 *   rename  = the folder (and so the GRUB entry) gets the new name.
 *   remove  = the folder goes.  Its disks stay in the shared pool (DESIGN-INSTALL-LAYOUT.md
 *             §지우기 — asking about the ones no other machine uses is a later stage). */
/* §clone — machine `from` → new machine `to`: settings and CMOS copied, a new id, no
 * snapshots / captures, the hard disks shared (the same pool images).  machines.cfg rewritten. */
EFI_STATUS mgr_clone(const char *install, const char *from, const char *to, char *err, UINTN cap);
/* The machine's id (MACHINE.INI [machine] id) → out.  create: make one (and write it)
 * when there is none.  FALSE = none (or could not write). */
BOOLEAN    mgr_machine_id(const char *machine_dir, char *out, UINTN cap, BOOLEAN create);
/* Free MB on the volume holding `path`; *sparse = FALSE where a file cannot be sparse
 * (ntfs3 · ntfs-3g · exFAT · FAT — an image takes its whole size when made).  The
 * New Machine wizard and Setup's New Disk Image both cap the sizes they offer at it. */
UINT64     mgr_vol_free_mb(const char *path, BOOLEAN *sparse);
#define    MGR_VOL_RESERVE_MB 64u    /* kept free on the volume */

/* §disk-sizes (2026-12-05 user) — a new image's size: the class's list (devspec CLASSES disk_sizes)
 * or a typed one.  Shared by New Machine and Setup ▶ New Disk Image. */
#define    MGR_DISK_MIN_MB    16u        /* a typed size below this is refused */
#define    MGR_DISK_MAX_MB    2097152u   /* 2 TiB — the most an MBR partition table addresses */
/* "340 MB" · "80 GB" · "1.5 GB" · "80G" (case and space free) → MB.  A bare number is refused
 * (MB or GB would be a guess).  FALSE + why. */
BOOLEAN    mgr_parse_size(const char *txt, UINT32 *mb, char *why, UINTN cap);
/* "340 MB" · "80 GB" · "1.5 GB" */
void       mgr_size_text(UINT64 mb, char *out, UINTN cap);

/* §pool-refs (DESIGN-INSTALL-LAYOUT.md §지우기) — pool image `img` named by a hard disk slot
 * ([hdd.N] image =) in a machine's TOPOLOGY.INI / TOPOLOGY.DEFAULTS.INI.
 *   mgr_pool_users          how many machines (but skip_machine) name it; names = "\"A\", \"B\""
 *   mgr_install_of_pool     <install> of `<install>/disks` when it has machines/ (else NULL)
 *   mgr_machine_pool_disks  the pool images a machine names (existing files), each with the
 *                           other machines that name it too
 *   mgr_delete_pool_disk    delete one (and its .osaw) */
typedef struct { char name[256]; UINT64 bytes; UINTN users; char who[160]; } mgr_pool_disk_t;
UINTN      mgr_pool_users(const char *install, const char *skip_machine, const char *img, char *names, UINTN cap);
const char *mgr_install_of_pool(const char *pool, char *out, UINTN cap);
UINTN      mgr_machine_pool_disks(const char *install, const char *machine, mgr_pool_disk_t *out, UINTN max);
EFI_STATUS mgr_delete_pool_disk(const char *install, const char *name, char *err, UINTN cap);

/* §pool-rename — `image = from` → `to` in the machines of the pool's install
 * (skip_dir = a machine folder to leave out, NULL = none).  Returns the files changed. */
UINTN      mgr_pool_rename_refs(const char *pool, const char *skip_dir, const char *from, const char *to);
/* The name offered for a new image: <machine>-<letter>.IMG, -2 … when taken in `dir`. */
void       mgr_default_disk_name(const char *dir, const char *machine, char letter, char *out, UINTN cap);

/* §copy-disk — copy file `src` to a new file `dst` (both bare names in `dir`) on a
 * worker thread: into a hidden `.<dst>.copying`, renamed to `dst` when whole.  Holes stay
 * holes where the volume can keep them.  One copy at a time.  `dst` gets `.IMG` when it has
 * no extension (dst_out = the final name).  Refused: a bad or taken name, too little space. */
EFI_STATUS mgr_copy_disk_start(const char *dir, const char *src, const char *dst,
                               char *dst_out, UINTN dst_cap, char *err, UINTN errcap);
/* A file name typed by the user → `out` (trimmed · with no extension typed, `like`'s
 * extension is added — `.IMG` when `like` is NULL).  FALSE + err: empty · leading dot ·
 * over 64 · a character no volume takes.  Used by copy and rename (§file-tools). */
BOOLEAN    mgr_disk_name_ok(const char *in, const char *like, char *out, UINTN cap, char *err, UINTN errcap);
/* Rename file `from` in `dir` to `to` (same check; to_out = the final name).  Refused while
 * a copy runs or when the name is taken.  The caller follows the references. */
EFI_STATUS mgr_rename_disk_image(const char *dir, const char *from, const char *to,
                                 char *to_out, UINTN to_cap, char *err, UINTN errcap);
/* Poll from the UI tick: 0 = no copy · 1 = running (*pct) · 2 = just finished · 3 = just
 * failed (msg says which / why) — 2 and 3 are reported once. */
int        mgr_copy_disk_poll(UINT32 *pct, char *msg, UINTN cap);
/* Wait for a running copy — the app is about to re-exec or exit (host/reset.c). */
void       mgr_copy_disk_drain(void);

BOOLEAN    mgr_machine_hidden(const char *install, const char *name);
EFI_STATUS mgr_set_hidden(const char *install, const char *name, BOOLEAN hidden);
EFI_STATUS mgr_rename(const char *install, const char *from, const char *to, char *err, UINTN cap);
EFI_STATUS mgr_remove(const char *install, const char *name, char *err, UINTN cap);

#endif /* UI_MANAGER_CREATE_H */
