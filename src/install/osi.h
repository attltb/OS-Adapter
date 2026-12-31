/*
 * install/osi.h — the installer core (DESIGN-INSTALL-LAYOUT.md §설치 프로그램 · 1 단계).
 *
 * One C core under both installers (Windows = Inno Setup + a C helper · Linux = GTK4 +
 * a pkexec helper).  No VMM dependency: plain C + the platform file (osi_linux.c now,
 * osi_win.c later).  Everything here is what the wizard pages and the helpers call:
 *
 *   volumes   — which host volumes can hold an install folder, and why not
 *   folder    — make / refresh an install folder from the payload (boot/ …)
 *   grub      — loader.cfg · machines.cfg (Manager only) · the Linux grub.d script ·
 *               the custom.cfg block (a GRUB we cannot run update-grub for)
 *   marker    — OSADAPTER.INI at the install folder's top: who/what this folder is
 *
 * The Manager owns machines.cfg after the install (manager_create.c
 * mgr_write_machines_cfg) — the core only writes the first one (Manager entry).
 */
#ifndef OSI_H
#define OSI_H

#include <stddef.h>
#include <stdint.h>

#include "ui/version.h"
#define OSI_VERSION        OSA_VERSION   /* ui/version.h — the one place */
/* dotted numbers, number by number (0.7 < 0.7.1 < 0.10) — <0 · 0 · >0 */
int  osi_version_cmp(const char *a, const char *b);
/* the version of a boot/ tree (its VERSION file; none = OSI_VERSION) */
void osi_boot_version(const char *boot_dir, char *out, size_t cap);
/* rewrite the marker (OSADAPTER.INI) — its version = what boot/ now holds */
int  osi_marker_touch(const char *dir);
/* machines.cfg: the «OS Adapter Manager (previous version)» block (boot.old) — remade from the Manager
 * entry; GRUB shows it only while boot.old is there (§self-update) */
int  osi_machines_cfg_prev(const char *in, char *out, size_t cap);
int  osi_machines_cfg_prev_file(const char *install);

/* ---- self-update (osi_update.c · Linux · DESIGN-SELF-UPDATE.md) ----------------------- */
#define OSI_UPDATE_URL "https://github.com/attltb/OS-Adapter/releases/latest/download/"
int osi_update_sig_ok(const char *msg, size_t n, const unsigned char sig[64]);
int osi_sha512_file(const char *path, unsigned char out[64], unsigned long long *size);
/* §나눠 받기: a piece's CONTENT hash — the members (top-level names under `dir`, files or folders) as
 * sorted «F path size sha512» / «L path target» / «- absent-member» lines, SHA-512 → 128 hex.
 * The same content gives the same hash whatever the mtimes or the order a tar holds it in. */
int osi_piece_hash(const char *dir, const char *const *members, int n, char hex[129], char *why, size_t wcap);
/* check: 0 + avail = the newer version ("" = none) · writes manager/UPDATE.INI · -1 + why */
int osi_update_check(const char *install, const char *base, char *avail, size_t acap, char *why, size_t wcap);
/* fetch: the newer release → boot.new/ (verified) · 0 + ver */
int osi_update_fetch(const char *install, const char *base, char *ver, size_t vcap, char *why, size_t wcap);
/* swap: boot.new → boot, boot → boot.old · 1 = swapped (ver) · 0 = nothing staged · -1 */
int osi_update_swap(const char *install, char *ver, size_t vcap, char *why, size_t wcap);
#define OSI_MOVING         ".moving"            /* §ins-move: in a folder that is being filled: cut off = cleared away next time */
#define OSI_MARKER_OLD     "OSADAPTER.OLD"      /* §ins-move: the marker of a folder whose install was moved away */
#define OSI_MARKER         "OSADAPTER.INI"      /* top of every install folder */
#define OSI_PATH_CAP       1024

/* ---- volumes ------------------------------------------------------------------ */

typedef enum {
    OSI_VOL_OK = 0,
    OSI_VOL_FAT32,          /* usable, but no file over 4 GB (no big disk image) */
    OSI_VOL_NOT_MOUNTED,    /* the host has not mounted it — the installer writes through the host */
    OSI_VOL_READ_ONLY,
    OSI_VOL_ENCRYPTED,      /* BitLocker · LUKS — GRUB and our kernel cannot read it */
    OSI_VOL_FS_UNSUPPORTED, /* btrfs · xfs · LVM … — not one GRUB+our kernel both read/write */
    OSI_VOL_REMOVABLE,      /* ① lists fixed disks; a USB volume is ② (boot USB) */
} osi_vol_state_t;

typedef struct {
    char     dev[64];        /* /dev/nvme0n1p2 · later \\?\Volume{…} */
    char     disk[80];       /* the whole disk it is on */
    char     fstype[16];     /* ext4 · ntfs · exfat · vfat · … */
    char     uuid[64];       /* as GRUB `search --fs-uuid` takes it */
    char     label[64];
    char     mount[OSI_PATH_CAP];   /* "" = not mounted */
    uint64_t size;
    uint64_t avail;          /* 0 when not mounted */
    int      removable;
    osi_vol_state_t state;
} osi_volume_t;

/* Fill up to `cap` entries; returns the count (or -1 on error, msg in err). */
int         osi_volumes(osi_volume_t *v, int cap, char *err, size_t errcap);
const char *osi_vol_state_text(osi_vol_state_t s);   /* the wizard's dim «why» line */

/* The volume `path` lives on (longest mount-point prefix) and path's place on it
 * ("/OS Adapter"; "" when path is the volume's top).  0 = found. */
int osi_volume_of(const char *path, osi_volume_t *out, char *rel, size_t relcap);
#define OSI_PROGRAM_ROOM (700ull << 20)            /* what a new install folder takes: the program (~640 MB) and a little */

/* ---- install folder ----------------------------------------------------------- */

typedef struct {
    const char *payload;     /* the shipped boot/ tree (package: /usr/share/os-adapter) */
    const char *dest;        /* the install folder */
    int         bare_metal;  /* no console=ttyS0 on the kernel line (real hardware) */
    const char *kernel_args; /* extra tokens (tests: osaenv.X=Y · kvm_run_secs=N) */
    const char *vol_uuid;    /* tests only: the volume is not a host one (an image being
                              * built) — use this UUID and vol_rel instead of osi_volume_of */
    const char *vol_rel;
    int         allow_older; /* replace a NEWER boot/ (one the self-update brought) with this older payload —
                              * refused otherwise (DESIGN-SELF-UPDATE.md §구현 순서 8: the folder updates itself) */
} osi_folder_req_t;

/* Make the folder (new) or refresh its boot/ (an existing install — machines,
 * disks, manager settings and machines.cfg's machine entries stay).  Writes the
 * marker, loader.cfg (volume UUID + path, from osi_volume_of) and, on a new
 * install, machines.cfg with the Manager entry only.  0 = ok. */
int osi_folder_install(const osi_folder_req_t *r, char *err, size_t errcap);

/* Read a folder's marker: 0 = it is an install folder (id/version filled). */
int osi_marker_read(const char *dir, char *id, size_t idcap, char *ver, size_t vercap);

/* Find install folders on the mounted volumes (③ «bundle only» · uninstall ·
 * update): top-level and one level down (a folder on the volume's top).  Returns
 * the count; paths in out[i]. */
int osi_find_installs(char (*out)[OSI_PATH_CAP], int cap);

/* ---- GRUB ------------------------------------------------------------------------ */

/* machines.cfg text for the machine folders under machines_dir (see osi_core.c).  deflt:
 * NULL (the installer) · OSI_DEFAULT_MANAGER · a machine name (test images). */
#define OSI_DEFAULT_MANAGER "\x01manager"
int osi_machines_cfg_text(const char *machines_dir, int bare, const char *extra, const char *deflt,
                          char *out, size_t cap);

/* loader.cfg text — what a GRUB outside the folder needs to reach it. */
int osi_loader_cfg(const char *uuid, const char *rel, char *out, size_t cap);

/* the loader a Linux's GRUB gets: ESP `boot` "" = osi_loader_cfg, else the hand-over list on that ESP (§own-grub) */
int osi_loader_cfg_at(const char *boot, const char *uuid, const char *rel, char *out, size_t cap);
int osi_loader_parse(const char *txt, char *uuid, size_t ucap, char *rel, size_t rcap);

/* ---- §own-grub (osi_place.c on Linux · osi_win.c on Windows): OUR GRUB on the ESP, and the list a Linux's GRUB shows --------------------
 * EFI/OSAdapter: grubx64.efi (+ shimx64.efi · mmx64.efi under Secure Boot) · grub.cfg (ours) · menu.cfg (the Linux's
 * GRUB menu: names only) · next.env (the name handed over).  The kernel is always in the install folder. */
#define OSI_ESP_DIR    "/EFI/OSAdapter"
#define OSI_OLD_MARK   "GRUBMENU.TXT"        /* 2026-11-27 – 12-18: «OS Adapter is in that Linux's menu» — nobody reads it any more */
#define OSI_FW_MARK    "# OS Adapter — the firmware boot entry of a Linux computer"    /* grub.cfg's first line: ours to renew / remove */
#define OSI_PREV_BEGIN "# >>> OS Adapter previous version (while boot.old is there — DESIGN-SELF-UPDATE.md)"
#define OSI_PREV_END   "# <<< OS Adapter previous version"
int osi_host_menu_text(const char *machines_cfg, int old, const char *id, char *out, size_t cap);
int osi_own_grub_cfg(const char *esp, const char *uuid, const char *rel, const char *id, char *out, size_t cap);
/* the ESP an install folder's GRUB is on (manager/BOOTESP.INI).  -1 = none */
int osi_place_uuid(const char *install, char *out, size_t cap);
int osi_fw_entry_there(void);                       /* Linux: the firmware's boot menu has OS Adapter (no rights needed) */
int osi_bootesp_text(const char *uuid, char *out, size_t cap);          /* that file's text */
/* 0 = our GRUB is on an ESP for this folder · 1 = it cannot be (legacy BIOS · no ESP · no room; why in msg) ·
 * -1 = refused: another OS Adapter install has the place, or the folder has no kernel */
int osi_place_make(const char *install, const char *payload, char *msg, size_t mcap);
int osi_place_check(const char *install, char *msg, size_t mcap);       /* that refusal, before anything is copied */
/* the ESP brought in step with the folder (a machine made or deleted · a new version's GRUB); no ESP = nothing.  -1 + msg */
int osi_place_sync(const char *install, char *msg, size_t mcap);
/* §boot-names: only the machine names this Linux's GRUB reads (menu.cfg), of the folder and on the ESP OSI_LINUX_CONF names —
 * what a user without root may ask for (os-adapter-boot.socket): nothing else of a folder the user can write is taken over */
int osi_place_names(char *msg, size_t mcap);
#define OSI_NAMES_FIFO "/run/os-adapter/boot-names"
/* install NULL / unreachable = the files are only deleted */
int osi_place_remove(const char *install, char *msg, size_t mcap);
int osi_place_gone(void);                           /* Linux · §rm-any: another system took this Linux's install out of the boot menu */
/* 1 = this Linux's GRUB reads a folder on another disk than its own (a warning in msg) */
int osi_place_far(const char *install, char *msg, size_t mcap);

/* The Linux /etc/grub.d script (DESIGN §리눅스 배포 · memtest86+ 꼴).  It reads
 * OSI_LINUX_CONF at update-grub time and emits the folder's loader.cfg — plus
 * os-prober's timeout rule, so a host whose menu is hidden (Ubuntu's single-OS
 * default) shows it. */
#define OSI_LINUX_GRUBD   "/etc/grub.d/30_os-adapter"
#define OSI_LINUX_CONF    "/etc/default/os-adapter"
const char *osi_grubd_script(void);

/* OSADAPTER.INI's text → id · version.  0 = an install marker (it has an id). */
int osi_marker_parse(const char *txt, char *id, size_t idcap, char *ver, size_t vercap);

/* §ext4-find (2026-11-27 user): a READ-ONLY ext2/3/4 reader (osi_ext4.c) — Windows' Setup looks into a Linux's volume for
 * an install folder made there, only to tell the user (③ cannot use it: only a running Linux writes its volumes).
 * The volume = a read callback (0 = all n bytes read).  open: NULL + why when not ext2/3/4 or not readable here. */
typedef int (*osi_ext4_read_fn)(void *ctx, uint64_t off, void *buf, size_t n);
typedef struct osi_ext4 osi_ext4_t;
osi_ext4_t *osi_ext4_open(osi_ext4_read_fn rd, void *ctx, char *why, size_t wcap);
void osi_ext4_close(osi_ext4_t *e);
int osi_ext4_dirty(const osi_ext4_t *e);        /* the journal still needs recovery (that Linux did not shut down cleanly) */
const char *osi_ext4_label(const osi_ext4_t *e);
int osi_ext4_read_file(osi_ext4_t *e, const char *path, char *buf, size_t cap, size_t *n);   /* NUL-terminated */
int osi_ext4_list_dirs(osi_ext4_t *e, const char *path, char (*names)[256], int cap);
/* install folders in that volume: /etc/default/os-adapter's OSA_INSTALL_DIR · /var/lib/os-adapter · the top · each
 * top-level folder.  `os` = /etc/os-release's PRETTY_NAME ("" = not a root volume). */
typedef struct { char path[OSI_PATH_CAP], id[64], ver[16]; } osi_ext4_install_t;
int osi_ext4_find_installs(osi_ext4_t *e, osi_ext4_install_t *out, int cap, char *os, size_t ocap);

/* osi_grub_stub_parse: a distro's ESP stub («search.fs_uuid U root» · «search … --fs-uuid --set=dev U»,
 * «set prefix=($root)'/boot/grub'») → the volume UUID and the prefix path on it.  -1 + why. */
int osi_grub_stub_parse(const char *txt, char *uuid, size_t ucap, char *prefix, size_t pcap, char *why, size_t wcap);

/* §boot-owner (DESIGN §grub-mark — «the OS the installer runs in» vs «the OS whose GRUB the computer
 * boots»): a UEFI load option (the bytes of Boot#### without the efivarfs attribute word) → its attributes,
 * the GPT partition GUID of its HD() node ("" = none) and its File() path («\EFI\ubuntu\shimx64.efi», ""
 * = none).  0 = parsed, -1 = malformed. */
#define OSI_LOAD_OPTION_ACTIVE 0x1u
int osi_efi_load_option_parse(const unsigned char *v, size_t n, unsigned *attr, char *partguid, size_t gcap,
                              char *path, size_t pcap);

/* Linux: run the distro's GRUB config generator (update-grub · grub2-mkconfig ·
 * grub-mkconfig).  `which` gets the command used.  0 = ok. */
int osi_linux_grub_update(char *which, size_t whichcap, char *err, size_t errcap);
/* Linux: write OSI_LINUX_CONF + OSI_LINUX_GRUBD for install folder `dest`
 * (root = prefix for tests: "" on the host). 0 = ok. */
int osi_linux_grub_install(const char *root, const char *dest, int menu, char *err, size_t errcap);   /* menu 0 = not in this Linux's GRUB */
/* may this Linux's GRUB menu get OS Adapter?  1 · 0 + why (another system's GRUB starts this computer · no GRUB here) */
int osi_linux_menu_can(char *why, size_t wcap);
int osi_linux_menu_there(void);                                /* grub.cfg has our block now */
/* /etc/default/os-adapter's value of `key` ("" = none) */
void osi_linux_conf_get(const char *key, char *out, size_t cap);
int osi_linux_grub_remove(const char *root, char *err, size_t errcap);
/* ③ the management programs only: record `dest` (installed from another system, or on a removable drive) as the folder this
 * Linux's Manager and Disks open — the folder's boot side is not touched, now or when the package is removed.
 * 0 = done · 1 = it is this Linux's own install already · -1 + err */
int osi_linux_bundle(const char *dest, char *err, size_t errcap);
int osi_linux_tools_only(void);                                /* recorded that way */
/* the recorded folder, wherever its volume is mounted now; `mount` = mount it when it is not (udisks) */
int osi_linux_own_dir(char *out, size_t cap, int mount, char *err, size_t errcap);
int osi_udisksctl(char *out, size_t cap, const char *a1, const char *a2, const char *a3, const char *a4);

/* §boot-owner on Linux: which GRUB does this computer boot by default — this Linux's own?  Reads BootOrder's
 * first active entry; when it is a GRUB on an ESP (a folder with a grub.cfg stub) the stub names the volume +
 * prefix of that GRUB's config, compared with this Linux's /boot/grub(2).
 *   SELF    = this Linux's GRUB (or the default is not a GRUB at all — Windows Boot Manager first: this
 *             Linux is reached through its own GRUB from the firmware menu, so that is where the entry goes)
 *   OTHER   = another system's GRUB: esp_dir «/EFI/ubuntu» · esp_dev its partition
 *   UNKNOWN = cannot tell (legacy BIOS · no stub · no rights) — `why`; callers treat it as SELF and say so */
enum { OSI_OWNER_SELF, OSI_OWNER_OTHER, OSI_OWNER_UNKNOWN };
typedef struct { int kind; char esp_dir[128], esp_dev[64], entry[64], why[300]; } osi_owner_t;
int osi_linux_boot_owner(osi_owner_t *o);
/* §owner (2026-11-25 user): the install folder belongs to the user who installed it — the one pkexec /
 * sudo ran us for (PKEXEC_UID · SUDO_UID) — so OS Adapter Manager on their desktop may edit it (the
 * appliance gives back what it writes as root — appliance-init give_back).  No such user (a root login)
 * or a volume with no Unix owners (NTFS · exFAT · FAT): left as it is.  Prints what it did. */
void osi_linux_give_to_user(const char *dest);
/* §host-clock (docs/host/DESIGN-HOST-CLOCK.md).  osi_plat_timezone: this OS's zone as a POSIX TZ string ("KST-9").
 * osi_clock_get: the install folder's zone + Internet Time.  osi_linux_chip_seed: what this computer's clock chip
 * holds under this Linux, into its manager/hosts/<id>.ini when it has none.  osi_linux_clock_net: ask a time server
 * (SNTP), write «<UTC - CLOCK_BOOTTIME, ms> <utc|local|?>» to `out`; nothing on this computer is set. */
int  osi_plat_timezone(char *out, size_t cap);
int  osi_clock_get(const char *install, char *tz, size_t cap, int *net);
void osi_linux_chip_seed(const char *dest);
int  osi_linux_clock_net(const char *install, const char *out, char *msg, size_t mcap);
/* §boot-name (2026-12-16 user): «OS Adapter» in the firmware's own boot menu, like any OS installed on this computer —
 * a Boot#### for our GRUB on the ESP osi_place_make put it on, LAST in BootOrder (what the computer starts by default
 * does not change).  `msg` = what happened; -1 = not made.  (osi_place_remove takes it out.) */
int osi_linux_fw_entry(const char *dest, char *msg, size_t mcap);

/* §mok — Secure Boot (DESIGN-SELF-UPDATE.md §Secure Boot (A) · 2026-11-24): the kernel comes signed with the
 * OS Adapter PROJECT key (tools/make-release.sh); the installer enrolls the project certificate (built in —
 * project_sb_cert.h) once as a MOK: mokutil --import, `mok_password` = the one-time password MokManager asks
 * at the next boot.  Nothing is signed on this computer and no key lives here.  Off = nothing to do.
 * `kernel` = the bzImage about to be installed (the payload's — checked BEFORE anything is copied): unsigned
 * (a development build) is refused when Secure Boot is on.  `msg` = what happens next. */
enum { OSI_SB_OFF, OSI_SB_ENROLLED, OSI_SB_ENROLL };
int osi_secure_boot_on(void);
/* a PE file (the kernel) with an Authenticode signature — its security directory is not empty: 1 · 0 = none · -1 = cannot be read.
 * Which key signed it is not looked at.  The setups ask it before their first question: an unsigned build cannot be installed
 * on this computer while Secure Boot is on.  `h` = the file's first KB. */
int osi_pe_signed(const char *path);
int osi_pe_head_signed(const unsigned char *h, size_t n);
int osi_linux_sb_state(void);
/* In the appliance: the MokTimeout the installer set to -1 back to what it was (manager/MOKTIMEOUT.TXT) once no
 * enrolment is pending.  1 = put back · 0 = nothing to do / still pending · -1 = msg says why. */
int osi_linux_mok_timeout_restore(const char *install, char *msg, size_t mcap);       /* OSI_SB_* — no root needed (the wizard asks for a password only on ENROLL) */

int osi_linux_sb_enroll(const char *kernel, const char *dest, const char *mok_password, char *msg, size_t msgcap, char *err, size_t errcap);

/* §luks-tpm (DESIGN-INSTALL-LAYOUT · 사용자 12-10 «경고 후 진행»): LUKS volumes whose TPM key (systemd-cryptenroll ·
 * clevis) is sealed to a PCR this install changes — 1 (the firmware's boot
 * entries — §boot-name) always · 8 · 9 (update-grub: GRUB's commands and files) with `menu`, 14
 * (shim's MOK list) when `mok_new` (our certificate is about to be enrolled).  The TPM will not unlock them once:
 * the passphrase is asked at the next start, then the key is sealed again.  Root (reads the LUKS headers).
 * `out` = one warning line per key (with the command that seals it again) · returns their number. */
int osi_linux_luks_tpm_at_risk(int mok_new, int menu, char *out, size_t cap);

/* ---- ② boot USB (DESIGN §② 부팅 USB — always wiped and partitioned · 2026-11-24) ---- */

typedef struct {
    char     dev[64];        /* /dev/sdb */
    char     model[136];     /* vendor + model, for the wizard and the warning */
    uint64_t size;
    int      removable;      /* RM · HOTPLUG · usb — only these are offered */
    int      system;         /* holds a mounted /, /boot, /boot/efi, /usr … — never offered */
} osi_disk_t;
int osi_disks(osi_disk_t *d, int cap, char *err, size_t errcap);

#define OSI_USB_ESP_MB   64
typedef struct {
    const char *dev;          /* the whole disk — everything on it is erased */
    const char *payload;      /* as osi_folder_req_t (must hold EFI/BOOTX64.EFI) */
    const char *allow_fixed;  /* tests: the exact dev path of a non-removable disk to accept */
    int         test_serial;  /* tests: kernel console + GRUB on the serial port too */
    void      (*progress)(const char *step, void *ctx);
    void       *ctx;
} osi_usb_req_t;
/* Erase `dev`, GPT = ESP (FAT32, OSI_USB_ESP_MB) + «OS Adapter» (exFAT, the rest, its
 * top = the install folder), the payload's GRUB at \EFI\BOOT\BOOTX64.EFI with a
 * grub.cfg beside it (timeout + the folder's loader.cfg).  Root.  0 = ok. */
int osi_usb_write(const osi_usb_req_t *r, char *err, size_t errcap);
/* §usb-busy — Linux: 1 = a program keeps `dev` from being unmounted, `who` = its name (as a user: one of theirs) */
int osi_drive_in_use(const char *dev, char *who, size_t cap);
/* The grub.cfg next to the boot USB's BOOTX64.EFI (the payload's GRUB reads
 * $cmdpath/grub.cfg): a visible menu for a few seconds, then the folder's loader. */
#define OSI_USB_TIMEOUT  5
int osi_usb_grub_cfg(const char *uuid, int serial, char *out, size_t cap);

#ifdef _WIN32
/* ---- Windows (osi_win.c) — the boot entry on a Windows computer ------------------------ */
/* §ins-change: the OS Adapter of this computer.  0 = none · 1 = in its boot menu: `path` · 2 = the same, on a volume Windows cannot
 * use (`path` = words that say which) · 3 = a folder that is in no boot menu, the only one there is */
int osi_win_there(char *path, size_t cap);
/* after osi_win_there = 2: that place in parts — the Linux's name (may be empty) · the folder in its volume · disk · partition numbers */
int osi_win_there_other(char *os, size_t ocap, char *path, size_t pcap, int *disk, int *part);
int osi_win_other_remove(char *note, size_t ncap);  /* §rm-any: osi_win_there = 2 → out of the boot menu */
int osi_win_there_shim(void);                       /* its boot files are the Secure Boot ones */
/* §ext4-find: install folders inside the Linux (ext2/3/4) partitions of this computer's disks, read raw and read-only
 * (an administrator).  Each = where (disk · partition · that Linux's name) and the folder in that volume. */
typedef struct { int disk, part, dirty; char os[128], label[17]; osi_ext4_install_t in; } osi_win_linux_install_t;
int osi_win_find_linux_installs(osi_win_linux_install_t *out, int cap);
/* `sb` (§mok on Windows): the ESP folder gets the payload's Microsoft-signed shim (shimx64.efi) + its MokManager
 * (mmx64.efi) + our project-signed GRUB as grubx64.efi (shim's default second stage), and the entry starts the shim */
/* §own-grub: the entry is last in the firmware's order, Windows starts as before.  note = BitLocker suspended for one start (only an
 * install of before 2026-12-18 that had GRUB first) */
int osi_win_boot_install(const char *payload, const char *dest, int sb, char *guid_out, size_t gcap, char *note, size_t ncap, char *err, size_t errcap);
int osi_win_system_bitlocker(void);
/* §bl-guard: BitLocker suspended for one restart before Windows' boot path changes (a «GRUB first» install of before 2026-12-18 only) */
int osi_win_bitlocker_guard(int first, char *msg, size_t mcap, char *err, size_t errcap);
/* §mok on Windows — as osi_linux_sb_* but without mokutil: MokNew (the project certificate as an EFI signature
 * list) and MokAuth (SHA-256 of MokNew ‖ the password in UCS-2 — shim's plain-hash form) are written straight
 * into the firmware variables · MokTimeout -1, the old value noted in manager/MOKTIMEOUT.TXT (the appliance's
 * mok-timeout-restore puts it back).  «Enrolled» = MokListRT holds the certificate — it exists only when shim
 * started this boot, so a Windows booted by its own boot manager always reads ENROLL. */
int osi_win_sb_state(void);
int osi_win_sb_enroll(const char *kernel, const char *dest, const char *mok_password, char *msg, size_t msgcap, char *err, size_t errcap);
void osi_win_mok_cancel(void);
/* the firmware db trusts our shim's signer (EFI\SHIMX64.CA): 1 yes (or Secure Boot off) · 0 no (`ca` = the CA it
 * wants) · -1 cannot tell */
int osi_win_shim_trusted(const char *cafile, char *ca, size_t cap);    /* uninstall: a request still pending (MokNew · MokAuth) is dropped */
/* What this computer's installation is: %ProgramData%\OS Adapter\install.ini (dest · the bcd entry).
 * write(NULL, NULL) deletes it. */
int osi_win_open_to_users(const char *dest);       /* §nt-acl: what Linux made there gets the rights of what is made here · how many items */
int osi_win_conf_write(const char *dest, const char *guid);
int osi_win_conf_read(char *dest, size_t dcap, char *guid, size_t gcap);
#endif

/* the management programs' names on the host OS (2026-12-27 user) — the boot menu's entry stays «OS Adapter Manager» */
#define OSI_NAME_MANAGER "Machine Manager (OS Adapter)"
#define OSI_NAME_DISKS   "Disk Mounter (OS Adapter)"
#define OSI_NAME_SETUP   "Installer (OS Adapter)"        /* the Linux wizard — Windows' setup.exe is «OS Adapter Setup» */

/* ---- a machine's hard disks on the host OS (osi_disks.c · the image mount bundle «OS Adapter Disks») ---- */
typedef struct {
    char slot[24];                  /* «Hard Disk 1» */
    char where[24];                 /* «Primary Master» */
    char ref[OSI_PATH_CAP];         /* TOPOLOGY image = … */
    char name[256];                 /* the image's file name */
    char path[OSI_PATH_CAP];        /* on this host — "" when it cannot be reached (why) */
    char why[160];
    int  passthrough;               /* a physical disk (path = its /dev node here, found by its identity) */
    char id_gpt[40], id_mbr[12], id_volser[12];   /* TOPOLOGY identity_gpt_disk · identity_mbr · identity_volser */
} osi_mdisk_t;
typedef struct { char dev[48]; char mnt[OSI_PATH_CAP]; } osi_mpart_t;
int osi_list_machines(const char *install, char (*names)[256], int cap);
int osi_machine_disks(const char *install, const char *machine, osi_mdisk_t *out, int cap);
/* Linux (udisks) · Windows (virtdisk: the image attached as a fixed VHD — a 512-byte footer appended for the
 * mount and cut off at the unmount, §vhd-tail).  `target` = an image file, or a physical disk (Linux: its /dev
 * node — its partitions mounted as they are, only udisks' own mounts (/media) ever unmounted · Windows:
 * «\\.\PhysicalDriveN» — Windows mounts it itself; shown, not mounted or unmounted here).
 * attached = an image: a loop device / an attached VHD backs it · a physical disk: something on it is mounted.
 * parts: Linux «/dev/loop3p1» + mount point · Windows «Volume{…}» + its drive letter («D:\»). */
int osi_disk_state(const char *img, osi_mpart_t *parts, int cap, int *attached);
int osi_disk_mount(const char *img, char *err, size_t errcap);     /* err may carry a note on success */
int osi_disk_unmount(const char *img, char *err, size_t errcap);
int osi_disk_ours(const char *target);              /* mounted by osi_disk_mount (a runtime mark) */
int osi_vhd_strip(const char *img);                 /* §vhd-tail: a footer a Windows mount left → cut off (1 = cut) */
int osi_box_check(const char *install, const char *machine, char *msg, size_t cap, char (*phys)[48], int *nphys);
/* ---- §bm-install: machines with their disks from one install folder into another (osi_import.c) ---- */
#define OSI_IMPORT_DISKS 16
#define OSI_IMPORT_SPARE (256ull << 20)            /* left free on the target */
typedef struct {
    char name[256], why[128], note[128];           /* why: it cannot be copied · note: it can, but something stays behind */
    uint64_t own, media;                           /* its folder (settings · snapshots) · the CDs / floppies in its drives */
    int ndisks, disk[OSI_IMPORT_DISKS];            /* its hard disk images, by number: machines that share one name the same number */
    uint64_t disk_bytes[OSI_IMPORT_DISKS];         /* what each takes on the target */
} osi_import_t;
typedef int (*osi_import_progress_fn)(void *ctx, uint64_t done, uint64_t total, const char *what);     /* not 0 = stop */
int osi_import_list(const char *src, const char *dst, osi_import_t *out, int cap);                     /* dst need not exist yet */
/* the CD and floppy images the user keeps on the source: a folder («GAMES»), or those lying loose («.») · «disks/…» = in its pool */
typedef struct { char key[264], at[OSI_PATH_CAP]; uint64_t bytes; int files, images; } osi_import_media_t;   /* at: the folder that has the images, from the top */
int osi_import_media(const char *src, osi_import_media_t *out, int cap);
int osi_move_run(const char *src, const char *dst, const char *old_abs, const char *new_abs, osi_import_progress_fn cb, void *ctx, char *err, size_t errcap);
int osi_move_look(const char *src, const char *dst, char *err, size_t errcap);          /* could it be done (all readable · room)?  Writes nothing */
/* a machine, the Manager or another program uses the install folder now (or an image of it is mounted): `who` */
int osi_folder_in_use(const char *dir, char *who, size_t cap);
uint64_t osi_used_by(const char *dir, int top);    /* what a folder takes on its disk (holes do not count) · top: an install's, without its program */
uint64_t osi_folder_sig(const char *dir);          /* changes when a file of the install (not its program) does */
int osi_disk_in_use(const char *src, const char *dev, char *who, size_t cap);   /* a machine of install `src` has the whole disk of volume `dev` as its own */
int osi_head_in_use(const char *src, const unsigned char *head, char *who, size_t cap);      /* the same, by the disk's first 8192 bytes */
int osi_import_run(const char *src, const char *dst, const char *const *names, int n, const char *const *media, int nmedia, osi_import_progress_fn cb, void *ctx, char *err, size_t errcap);
/* ---- §machine-pkg: machines with their disks and media as one file, to carry to another computer (osi_pkg.c) ---- */
#define OSI_PKG_EXT ".osapkg"
#define OSI_PKG_STAGE ".osapkg-import"            /* in the install folder while a package is brought in */
/* what of install `src` (machines · media keys as osi_import_list / _media give them) → `file` (replaced when it is whole) */
int osi_pkg_export(const char *src, const char *file, const char *const *names, int n, const char *const *media, int nmedia, osi_import_progress_fn cb, void *ctx, char *err, size_t errcap);
/* what `file` has, in the same terms: how many machines, -1 = not a whole package (err) */
int osi_pkg_list(const char *file, const char *dst, osi_import_t *out, int cap, osi_import_media_t *media, int mcap, int *nmedia, char *err, size_t errcap);
int osi_pkg_import(const char *file, const char *dst, const char *const *names, int n, const char *const *media, int nmedia, osi_import_progress_fn cb, void *ctx, char *err, size_t errcap);
void osi_pkg_clean(const char *dst);               /* what an import that was cut off (power) left */
#ifndef _WIN32
/* ---- §bm-install: onto this computer from the boot USB, no OS under us (osi_bare.c) ---- */
typedef struct {
    char dev[64], fstype[16], label[64], uuid[64], disk[96], os[96];      /* disk: its model · os: the system on the volume */
    char why[160], dest[300];                      /* why: not possible · dest: the folder, from the volume's top */
    uint64_t size, avail;
    int installed;                                 /* OS Adapter is in dest already */
    int taken;                                     /* `why` is only that an install is on another volume: it can be moved here */
    uint64_t used;                                 /* installed: what its folder takes, without the program */
} osi_bare_vol_t;
typedef struct { const char *dev, *rel, *from; const char *const *machines; int nmachines; const char *const *media; int nmedia; } osi_bare_req_t;   /* rel NULL = the volume's dest */
int osi_bare_volumes(const char *from, osi_bare_vol_t *v, int cap, char *err, size_t errcap);
/* §ins-move: the install on `old` goes to `dev` whole · then, when the user wants, the old folder is deleted */
int osi_bare_rw_begin(const char *dir, char *top, size_t tcap, char *err, size_t errcap);   /* §machine-pkg */
void osi_bare_rw_end(const char *top);
int osi_bare_move(const char *from, const char *old, const char *dev, osi_import_progress_fn cb, void *ctx, char *err, size_t errcap);
int osi_bare_forget(const char *old, const char *rel, char *err, size_t errcap);
int osi_bare_install(const osi_bare_req_t *r, osi_import_progress_fn cb, void *ctx, char *err, size_t errcap);
/* (root, through pkexec) open whole disk `dev` and send it to the runner listening on unix socket `sock`. */
int osi_open_disk_send(const char *dev, const char *sock, char *err, size_t errcap);
/* (root, through pkexec) §usb-allow — from now on the user at this computer may open the USB device plugged in at `port`
 * ("1-2.3"), which must be `id` ("vvvv:pppp"): one line in OSI_USB_RULES, kept for the next time it is plugged in. */
#define OSI_USB_RULES "/etc/udev/rules.d/70-os-adapter-usb.rules"
int osi_usb_allow(const char *port, const char *id, char *err, size_t errcap);
#else
/* (administrator, through UAC) §win-box: lock and dismount the volumes of «\\.\PhysicalDriveN» `dev`, open it, and
 * give the handles to process `pid` (inheritable — they go along its execv) · the answer goes to its pipe:
 * «ok h=<disk> v=<volume>…» or «err <why>».  The locks live as long as the handles: the runner closes them. */
int osi_open_disk_give(const char *dev, const char *pipe, unsigned long pid, char *err, size_t errcap);
#endif

/* ---- platform (osi_linux.c · osi_win.c) --------------------------------------------- */
int osi_plat_mkdirs(const char *path);                            /* mkdir -p */
int osi_plat_copy_tree(const char *src, const char *dst, char *err, size_t errcap);
int osi_plat_write_atomic(const char *path, const char *data, size_t n);
int osi_plat_read(const char *path, char *buf, size_t cap, size_t *n);   /* 0 = ok */
int osi_plat_is_dir(const char *path);
int osi_plat_exists(const char *path);
int osi_plat_is_abs(const char *path);                           /* «/…» · «C:\…» */
int osi_plat_rm_tree(const char *path);                           /* rm -rf */
int osi_plat_rename(const char *from, const char *to);
int osi_plat_list_dirs(const char *dir, char (*names)[256], int cap);
uint64_t osi_plat_tree_bytes(const char *path);                   /* du -b */   /* sub-folder names */
void osi_plat_new_id(char *out, size_t cap);                      /* UUID v4 text */

#endif
