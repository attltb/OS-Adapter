#include "tools/hist.h"
#include "host/runreg.h"
#include "tools/evpoint.h"   /* disk.read · disk.write (DESIGN-MACRO §5.3) */
#include "guest/usb/usb_auto.h"
#include "host/disk_optical.h"
#include "guest/disk/cd_pass.h"
#include <sys/stat.h>
#include "tools/timer.h"
#include "tools/selfcheck.h"
#include "tools/tsc.h"
#include "guest/disk/disk_internal.h"
#include "guest/disk/mmc.h"
#include "guest/usb/usb_msc.h"   /* §usb-msc */
#include "guest/usb/usb_ports.h"   /* §usb-auto */
#include "guest/virtio/virtio.h"   /* §virtio-blk */
#include "guest/disk/ata.h"
#include "guest/disk/fdc.h"
#include "guest/disk/cd_backend.h"
#include "guest/sound/cdda.h"
#include "guest/cmos/cmos.h"
#include "fs/meta.h"
#include "guest/disk/topology.h"
#include "guest/disk/disk_pool.h"
#include "fs/volume.h"
#include "config/setup_cfg.h"
#include "tools/host_disk.h"
#include "host/ro_volume.h"
#include "guest/disk/host_disk_backend.h"
#include "guest/disk/backend_selftest.h"
#include "guest/disk/cd_backend_selftest.h"
#include "tools/metadata.h"
#include "tools/serial.h"

/*
 * Topology-driven guest disk assembly.
 *
 * emu_disks[] is built from the topology declared in /TOPOLOGY.INI
 * (or built-in defaults), not from host-media detection.  Each
 * declared slot becomes an emu_disk_t with kind/topo_index set once;
 * backing (host_disk / cd_backend) gets attached in a later pass that
 * binds persistent identities (HDD image file / MBR / GPT disk) and
 * auto-mounts removable USB media into the remaining empty FDD/CD (never HDD)
 * slots.  Host media that doesn't correspond to any declared slot is
 * ignored by the guest (visible to the hypervisor UI only — policy
 * set out in experiments/README.md).
 */

/* ================================================================== */
/* Global state                                                        */
/* ================================================================== */

static emu_disk_t emu_disks[MAX_EMU_DISKS];
static UINTN       emu_disk_count;
/* §usb-live — the disks on the guest's USB ports, by port.  Not in emu_disks[]: they come and go while the guest runs
 * (guest/usb/usb_ports.c · vCPU), and disk_reload rebuilds that table. */
static emu_disk_t usb_disks[SETUP_USB_PORTS];
static BOOLEAN is_usb_slot(const emu_disk_t *d) { return d >= usb_disks && d < usb_disks + SETUP_USB_PORTS; }
static UINTN   pool_idx(const emu_disk_t *d)    { return is_usb_slot(d) ? DISK_POOL_USB(d - usb_disks) : d->topo_index; }

emu_disk_t *disk_get(UINTN index)
{
    if (index >= emu_disk_count)
        return NULL;
    return &emu_disks[index];
}

UINTN disk_count(void) { return emu_disk_count; }

/* Picker on-demand mount manager (fs/posix_host.c) — drop any host-side mount on
 * a disk now handed to the guest raw, so a mounted FS view can't coexist with
 * the guest writing the same disk's sectors. */
void pxh_disk_unmount_all(const char *disk_path);

static int mem_eq(const UINT8 *a, const UINT8 *b, UINTN n);   /* defined below */

/* TRUE when `hd` is the disk a passthrough slot names.  MBR: the volume serial is a tie-breaker when both sides have
 * one, and THE identity when the signature is 0 (FreeDOS's FD14LITE.img carries 0 — it names no disk on its own). */
BOOLEAN disk_slot_names(const host_disk_t *hd, const hdd_slot_t *s)
{
    if (s->id_type == HDD_IDENTITY_MBR)
        return !hd->is_gpt && hd->mbr_disk_signature == s->mbr_disk_signature &&
               !(s->mbr_volser && hd->mbr_volser && hd->mbr_volser != s->mbr_volser) &&
               !(s->mbr_disk_signature == 0 && (s->mbr_volser == 0 || hd->mbr_volser != s->mbr_volser));
    if (s->id_type == HDD_IDENTITY_GPT_DISK)
        return hd->is_gpt && mem_eq(hd->gpt_disk_guid, s->gpt_disk_guid, 16);
    return FALSE;
}

/* TRUE if `hd` is assigned as a whole-disk raw passthrough in the EFFECTIVE
 * topology — the config that takes effect at the next reset.  The picker is a
 * config editor, so this is what matters: a disk assigned to a passthrough slot
 * can't also be an image source (the next boot can't realize both), while a
 * disk just *disconnected* this session is free next boot and may be browsed.
 *
 * Deliberately NOT the live emu_disk binding: disk topology only re-binds on
 * Save & Reset, so during Setup the live state lags the user's edits (a just-
 * assigned disk isn't bound yet; a just-disconnected one still is).  The Setup
 * UI mirrors edits into the live topology immediately (pending_touched ->
 * topology_set_live), so topology_get() is the effective/pending config.  And
 * browsing a still-live-raw disk during Setup is safe anyway — the guest is
 * paused and our mount is read-only.
 *
 * A guest image file (topology `image =`) is always raw-bound to the guest. */
BOOLEAN disk_host_is_passthrough(const host_disk_t *hd)
{
    if (!hd) return FALSE;
    if (hd->is_guest_image || usb_ports_auto_has(hd)) return TRUE;
    const topology_t *t = topology_get();
    if (!t) return FALSE;
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++) {
        const hdd_slot_t *s = &t->hdd[i];
        if (!s->present) continue;
        if (disk_slot_names(hd, s)) return TRUE;
    }
    return FALSE;
}

/* ================================================================== */
/* BIOS drive number from slot                                         */
/* ================================================================== */

/* The position each CD slot's drive was bound at (power-on) — 0xFF = none. */
static UINT8 g_cd_bound_pos[TOPO_MAX_CD] = { [0 ... TOPO_MAX_CD - 1] = 0xFF };

/* §stor-ctl — the machine has this storage position (Machine ▶ Storage Controllers · VirtIO). */
static BOOLEAN pos_fitted(ide_position_t pos)
{
    const setup_cfg_t *sc = setup_cfg_get();
    return !sc || setup_storage_pos_live(sc, (int)pos);
}

static UINT8 bios_id_for(emu_disk_kind_t kind, UINT8 topo_idx)
{
    switch (kind) {
    case EMU_DISK_FDD: return (UINT8)(0x00 + topo_idx);
    case EMU_DISK_HDD: return (UINT8)(0x80 + topo_idx);
    case EMU_DISK_CD:  return (UINT8)(0xE0 + topo_idx);
    default:           return 0xFF;
    }
}

/* ================================================================== */
/* Host-media classifiers (geometry/content only, never slot choice)   */
/* ================================================================== */

typedef struct {
    UINT8  heads;
    UINT8  sectors_per_track;
    UINT16 cylinders;
    UINT16 total_sectors;
    UINT8  cmos_type;          /* fdd_type_t — drive type expected for media */
} floppy_format_t;

static const floppy_format_t floppy_formats[] = {
    { 2, 18, 80, 2880, FDD_TYPE_1_44M },  /* 1.44 MB */
    { 2,  9, 80, 1440, FDD_TYPE_720K  },  /* 720 KB  */
    { 2, 15, 80, 2400, FDD_TYPE_1_2M  },  /* 1.2 MB  */
    { 2,  9, 40,  720, FDD_TYPE_360K  },  /* 360 KB  */
    { 2, 36, 80, 5760, FDD_TYPE_2_88M },  /* 2.88 MB */
};
#define NUM_FLOPPY_FORMATS \
    (sizeof(floppy_formats) / sizeof(floppy_formats[0]))

/* Does this host disk hold a standard-format floppy image?  Fills CHS
 * in *param on match.  Optional *cmos_type_out gets the matching CMOS
 * drive-type code (fdd_type_t).  TRUE iff both geometry (via BPB) and
 * total size align with one of the recognized floppy formats. */
static BOOLEAN host_looks_like_floppy(host_disk_t *hd, drive_param_t *param,
                                      UINT8 *cmos_type_out)
{
    static UINT8 buf[512] __attribute__((aligned(512)));

    if (EFI_ERROR(host_disk_read(hd, 0, 1, buf)))
        return FALSE;

    UINT16 spt   = *(UINT16 *)(buf + 0x18);
    UINT16 heads = *(UINT16 *)(buf + 0x1A);

    for (UINTN i = 0; i < NUM_FLOPPY_FORMATS; i++) {
        const floppy_format_t *fmt = &floppy_formats[i];
        if (heads == fmt->heads && spt == fmt->sectors_per_track &&
            hd->total_sectors == fmt->total_sectors) {
            param->cylinders         = fmt->cylinders;
            param->heads             = (UINT8)fmt->heads;
            param->sectors_per_track = (UINT8)fmt->sectors_per_track;
            if (cmos_type_out) *cmos_type_out = fmt->cmos_type;
            return TRUE;
        }
    }
    return FALSE;
}

/* Form-factor compatibility: does a drive of `drive` type accept media
 * of `media` density?  Mirrors real PC behavior — 1.2M HD drive reads
 * 360K media, 1.44M HD drive reads 720K, 2.88M ED drive reads 720K and
 * 1.44M.  The 360K-only and 720K-only legacy entries (FDD_TYPE_360K /
 * FDD_TYPE_720K) accept only their exact density; we don't expose them
 * in the Setup UI but topology.ini parsing tolerates them. */
static BOOLEAN drive_accepts_media(fdd_type_t drive, UINT8 media)
{
    if (drive == FDD_TYPE_NONE || media == FDD_TYPE_NONE) return FALSE;
    switch (drive) {
    case FDD_TYPE_1_2M:                    /* 5.25" HD */
        return media == FDD_TYPE_360K || media == FDD_TYPE_1_2M;
    case FDD_TYPE_1_44M:                   /* 3.5"  HD */
        return media == FDD_TYPE_720K || media == FDD_TYPE_1_44M;
    case FDD_TYPE_2_88M:                   /* 3.5"  ED */
        return media == FDD_TYPE_720K || media == FDD_TYPE_1_44M ||
               media == FDD_TYPE_2_88M;
    case FDD_TYPE_360K:
    case FDD_TYPE_720K:
        return media == drive;
    default:
        return FALSE;
    }
}

/* Find the first FDD slot (A before B) whose configured drive type
 * accepts a media of the given CMOS type and is currently empty.  Used
 * by automount_usb to route a USB floppy stick.  Returns NULL when no
 * configured slot can take this density (caller falls through to HDD). */
static emu_disk_t *find_fdd_slot_for_media(UINT8 media_cmos_type)
{
    const topology_t *t = topology_get();
    if (!t) return NULL;
    for (UINTN i = 0; i < TOPO_MAX_FDD; i++) {
        if (!drive_accepts_media(t->fdd[i].type, media_cmos_type))
            continue;
        emu_disk_t *slot = disk_find_slot(EMU_DISK_FDD, (UINT8)i);
        if (slot && slot->host == NULL) return slot;     /* FDD empty = no host */
    }
    return NULL;
}

BOOLEAN disk_drive_accepts_media(fdd_type_t drive_type, UINT8 media_density)
{
    return drive_accepts_media(drive_type, media_density);
}

EFI_STATUS disk_image_classify_floppy(char *ref_text, fdd_type_t *out_density)
{
    if (!ref_text || !out_density) return EFI_INVALID_PARAMETER;
    *out_density = FDD_TYPE_NONE;

    fs_volume_t *vol = NULL;
    const char  *path = NULL;
    EFI_STATUS s = fs_volume_open_by_ref(ref_text, &vol, &path, FALSE); /* size probe */
    if (EFI_ERROR(s)) return s;

    fs_file_t *f = NULL;
    s = fs_file_open(vol, path, &f);
    if (EFI_ERROR(s)) { fs_volume_close(vol); return s; }

    UINT64 fsz = 0;
    fs_file_size(f, &fsz);

    /* Sector 0 lets a media with a trailing metadata tag still be classified
     * by its own BPB (see floppy_format_of).  A read failure is not fatal —
     * classification just falls back to the exact-size rule. */
    UINT8  boot[512];
    UINTN  got = 0;
    const UINT8 *bootp = NULL;
    if (!EFI_ERROR(fs_file_read(f, 0, boot, sizeof(boot), &got)) &&
        got == sizeof(boot))
        bootp = boot;

    fs_file_close(f);
    fs_volume_close(vol);

    *out_density = disk_image_floppy_type(fsz, bootp);
    return EFI_SUCCESS;
}

/* Public: any FDD slot in `t` whose drive type would accept this media
 * format?  Setup IDE-slot enumerator passes pending_topology so the
 * "USB floppy → suppress from HDD list" decision tracks WIP edits. */
BOOLEAN disk_any_fdd_accepts_media(const topology_t *t, UINT8 media_cmos_type)
{
    if (!t) return FALSE;
    for (UINTN i = 0; i < TOPO_MAX_FDD; i++)
        if (drive_accepts_media(t->fdd[i].type, media_cmos_type))
            return TRUE;
    return FALSE;
}

/* Does this host disk contain an ISO 9660 image?  Checks the Primary
 * Volume Descriptor signature ("CD001") at byte offset 0x8000. */
static BOOLEAN host_looks_like_cd(host_disk_t *hd)
{
    static UINT8 buf[512] __attribute__((aligned(512)));

    if (hd->total_sectors < 65)
        return FALSE;
    /* 0x8000 / 512 = LBA 64 in 512-byte sector addressing. */
    if (EFI_ERROR(host_disk_read(hd, 64, 1, buf)))
        return FALSE;
    return buf[1] == 'C' && buf[2] == 'D' && buf[3] == '0' &&
           buf[4] == '0' && buf[5] == '1';
}

/* Read CHS from a FAT BPB at LBA 0 (for HDD passthrough).  Returns
 * FALSE if there is no recognizable BPB; caller falls back to
 * synthesized geometry. */
/* Defined below — settles a candidate CHS into ATA-device shape. */
static void ata_settle_geometry(drive_param_t *param, UINT16 heads, UINT16 spt);

static BOOLEAN host_bpb_geometry(host_disk_t *hd, drive_param_t *param)
{
    static UINT8 buf[512] __attribute__((aligned(512)));

    if (EFI_ERROR(host_disk_read(hd, 0, 1, buf)))
        return FALSE;
    if (buf[0] != 0xEB && buf[0] != 0xE9)
        return FALSE;

    UINT16 bps = *(UINT16 *)(buf + 11);
    if (bps < 512 || bps > 4096 || (bps & (bps - 1)) != 0) return FALSE;
    UINT8  spc   = buf[13];
    if (spc == 0 || (spc & (spc - 1)) != 0) return FALSE;
    UINT8  nfats = buf[16];
    if (nfats < 1 || nfats > 2) return FALSE;
    UINT8  media = buf[21];
    if (media != 0xF0 && media < 0xF8) return FALSE;

    UINT16 spt   = *(UINT16 *)(buf + 24);
    UINT16 heads = *(UINT16 *)(buf + 26);
    if (spt < 1 || spt > 63 || heads < 1 || heads > 255) return FALSE;

    /* BPB values are INT 13h-shaped — settle them to device shape. */
    ata_settle_geometry(param, heads, spt);
    return TRUE;
}

/*
 * Settle a candidate CHS into the geometry an ATA DEVICE may report.
 *
 * The distinction this enforces: a BIOS's INT 13h geometry may use up to 255
 * heads (it multiplies heads to keep cylinders under 1024 on a big drive), but
 * the DEVICE cannot — the Device/Head register has 4 bits of head number, so 16
 * is the ceiling, and IDENTIFY has to stay inside it.  Candidates that come
 * from a guest's BPB or from our own synthesis are INT 13h-shaped and have to
 * be brought back to device shape here.
 *
 * Rule is 86Box's, verbatim (hdc_ide.c ide_hd_identify): in range → keep as-is;
 * out of range → clamp to 16/63 and RECOMPUTE cylinders so total capacity is
 * preserved, bounded by 16383 (the ATA-2 limit on IDENTIFY word 1).  Preserving
 * capacity is the part that matters — clamping heads while leaving the old
 * 1024-cylinder cap in place would have reported a 1 GB disk as ~504 MB.
 */
static void ata_settle_geometry(drive_param_t *param, UINT16 heads, UINT16 spt)
{
    if (heads < 1 || spt < 1) { heads = 16; spt = 63; }

    if (heads > 16 || spt > 63) {
        if (heads > 16) heads = 16;
        if (spt   > 63) spt   = 63;
    }
    param->heads             = (UINT8)heads;
    param->sectors_per_track = (UINT8)spt;

    UINT64 cyls = param->total_sectors / ((UINT64)heads * spt);
    if (cyls > 16383) cyls = 16383;
    param->cylinders = (UINT16)cyls;
}

static void synthesize_hdd_geometry(drive_param_t *param)
{
    /* 255 heads was an INT 13h-shaped choice; ata_settle_geometry brings it
     * back to what a device may report and keeps the capacity. */
    ata_settle_geometry(param, 16, 63);
}

/* CHS for a guest image disk (DESIGN-GUEST-DISK.md §장치 쪽).  Reads the
 * disk's own MBR (LBA 0) for a partition start, then reads that partition's
 * VBR for the BPB.  Falls back to 16/63 if anything is unreadable.
 *
 * ★This is the rule the guest's C: has always had (it was the «virtual disk»
 *   rule when C: was a region of our boot disk, read at base_lba instead of 0).
 *   An installed Win9x remembers its disk's CHS — another rule here would hand
 *   it a «new» disk. */
static void image_disk_geometry(host_disk_t *hd, drive_param_t *param)
{
    param->sectors_per_track = 63;
    param->heads             = 16;

    static UINT8 buf[512] __attribute__((aligned(512)));
    if (EFI_ERROR(host_disk_read(hd, 0, 1, buf))) goto finalize;
    if (buf[510] != 0x55 || buf[511] != 0xAA)             goto finalize;

    for (int i = 0; i < 4; i++) {
        UINT8 *pe    = buf + 446 + i * 16;
        UINT8  type  = pe[4];
        UINT32 plba  = *(UINT32 *)(pe + 8);
        if (type == 0 || plba == 0) continue;
        if (EFI_ERROR(host_disk_read(hd, plba, 1, buf))) break;
        UINT16 spt   = *(UINT16 *)(buf + 24);
        UINT16 heads = *(UINT16 *)(buf + 26);
        /* ★The BPB records the geometry the guest saw through INT 13h, and that
         * is a DIFFERENT layer from the one we are filling in here.  INT 13h
         * carries up to 255 heads because a BIOS multiplies heads to keep
         * cylinders under 1024 on a big drive; the ATA device itself cannot,
         * because the Device/Head register has only 4 bits of head number —
         * 16 is the ceiling, and IDENTIFY has to stay inside it.
         *
         * Adopting the BPB value verbatim conflated the two.  Measured
         * 2026-08-04: a Win95 install writes SecPerTrk=63 / NumHeads=64 (the
         * standard LBA-assist translation for a 1 GB drive), we handed 520/64/63
         * to IDENTIFY, and the period Award BIOS threw the drive out — it issued
         * exactly one IDENTIFY on that channel and moved on, where a good drive
         * gets IDENTIFY → EXECUTE DEVICE DIAGNOSTIC → RECALIBRATE → INITIALIZE
         * DEVICE PARAMETERS.  POST then showed `Pri. Master Disk : None` and the
         * machine could not boot its own installed system.  A blank disk has no
         * BPB to read, so it kept the 16/63 default and worked — which is why
         * this only bit after an OS had been installed.
         *
         * Clamping is not a loss: the BIOS re-derives its own translated
         * geometry from IDENTIFY, which is how it arrives back at 64 heads for
         * INT 13h on real hardware.  The BPB value is taken verbatim here and
         * settled by ata_settle_geometry() at `finalize`, which is also where
         * the capacity-preserving cylinder recompute happens. */
        if (spt >= 1 && spt <= 63 && heads >= 1 && heads <= 255) {
            param->sectors_per_track = (UINT8)spt;
            param->heads             = (UINT8)heads;   /* settled below */
        }
        break;
    }

finalize:
    ata_settle_geometry(param, param->heads, param->sectors_per_track);
}

/* ================================================================== */
/* Read / write dispatch                                               */
/* ================================================================== */

/* Pick the active backend for `disk`.  Priority: image > host.  Returns
 * NULL if the slot has no media bound. */
static disk_backend_t *select_backend(emu_disk_t *disk)
{
    if (!disk) return NULL;
    if (disk->image_drive)   return image_disk_as_backend(disk->image_drive);
    if (disk->host)          return host_disk_as_backend(disk->host);
    return NULL;
}

/* Whether a write to `disk` can land: FALSE for no media or a read-only backend (host_disk_t.read_only ·
 * a read-only library volume without overlay).  The devices that report a write done before the worker
 * performs it (ATA PIO · bus-master DMA — §disk-async) ask this when the write command arrives. */
BOOLEAN disk_is_writable(emu_disk_t *disk)
{
    disk_backend_t *be = select_backend(disk);
    return be && be->is_writable;
}

/* Containment bound — the guest must never address past the geometry it was
 * handed.  Enforced at the dispatch chokepoint, independent of any
 * guest-supplied partition table, so it covers passthrough and image disks
 * uniformly.  An
 * out-of-range access is a drive fault on real ATA (the ata.c caller maps the
 * error to ABRT/UNC), so rejecting the request is faithful, not a workaround. */
static BOOLEAN lba_range_ok(const emu_disk_t *disk, UINT64 lba, UINTN count)
{
    UINT64 total = disk->param.total_sectors;
    if (count == 0)
        return TRUE;
    return lba < total && (UINT64)count <= total - lba;
}

/* ================================================================== */
/* §host-io-leak — 상시 자가검사                                        */
/*                                                                     */
/* ATA/FDC 는 「BSP 단독, 동기 디스크 I/O」다: 게스트가 명령을 쓰면 그    */
/* 자리에서 호스트 read/write 를 **끝까지** 하고 그다음에 모델링한 완료   */
/* 지연을 건다.  그러므로 여기서 보낸 시간은 전부 **게스트가 멈춰 있던**  */
/* 시간이고, 그만큼 호스트 저장장치 성능이 게스트 시간축으로 샌다.        */
/* 타이머 평면에 §0.4-2 로 세운 불변식(*늦음이 시간축을 오염시키면 안     */
/* 된다*)의 디스크 판이고, 그 위반량을 재는 자가 여기다.                  */
/*                                                                     */
/* 비용: 명령당 rdtsc 2 회 + 비교 몇.  디스크 명령은 초당 수백을 안 넘는다. */
/* ★페이지 캐시가 따뜻하면 µs 라 «없는 것처럼» 보인다 — 그래서 max 와     */
/* 버킷을 같이 찍는다.  평균만 보면 이 결함은 영원히 안 보인다.           */
/* ================================================================== */
UINT64 g_diskio_async_n, g_diskio_wait_us, g_diskio_wait_max_us;   /* §disk-async — 넘긴 요청 수 · vCPU 가 그래도 기다린 시간 */
static void diskio_report(void);
UINT64 g_diskio_calls, g_diskio_us, g_diskio_max_us,
       g_diskio_over_1ms, g_diskio_over_10ms, g_diskio_sectors;

static void diskio_note(UINT64 t0, UINTN count)
{
    if (!selfcheck_on()) return;   /* §selfcheck — 기본 OFF.  rdtsc 쌍까지 같이 빠진다 */
    if (!tsc_per_us) return;
    UINT64 us = (tsc_rdtsc() - t0) / tsc_per_us;
    g_diskio_calls++;
    g_diskio_sectors += count;
    g_diskio_us += us;
    if (us > g_diskio_max_us)  g_diskio_max_us = us;
    if (us > 1000)  g_diskio_over_1ms++;
    if (us > 10000) g_diskio_over_10ms++;
    diskio_report();
}

static void diskio_report(void)
{
    /* 60 초마다, **또는** 명령 4096 개마다 한 줄.  ★시간 축만 두면 짧고 굵은
     * 워크로드(설치·부팅 버스트)가 통째로 안 찍힌다 — 실제로 그렇게 놓쳤다. */
    static UINT64 prev_raw;
    UINT64 now = tsc_rdtsc();
    if (!prev_raw) { prev_raw = now; return; }
    UINT64 dt_us = (now - prev_raw) / tsc_per_us;
    if (dt_us < 60000000ULL && g_diskio_calls < 4096 && g_diskio_async_n < 256) return;
    prev_raw = now;
    serial_printf("[diskio-selfcheck] %ds: cmds=%d (%d sectors)  게스트에 청구된 "
                  "호스트 I/O 합계=%d us  worst=%d us  >1ms=%d  >10ms=%d  · 비동기 %d 건 · 그래도 기다림 %d us (최대 %d us)\n",
                  (INT64)(dt_us / 1000000), (INT64)g_diskio_calls,
                  (INT64)g_diskio_sectors, (INT64)g_diskio_us,
                  (INT64)g_diskio_max_us, (INT64)g_diskio_over_1ms,
                  (INT64)g_diskio_over_10ms, (INT64)g_diskio_async_n, (INT64)g_diskio_wait_us, (INT64)g_diskio_wait_max_us);
    g_diskio_async_n = g_diskio_wait_us = g_diskio_wait_max_us = 0;
    g_diskio_calls = g_diskio_sectors = g_diskio_us = 0;
    g_diskio_max_us = g_diskio_over_1ms = g_diskio_over_10ms = 0;
}

/* ================================================================== */
/* §disk-async — 호스트 I/O 를 vCPU 밖으로 (위 §host-io-leak 의 처방)     */
/*                                                                     */
/* 작업자 스레드 하나가 요청을 «낸 순서대로» 처리한다(FIFO) — 같은 LBA 의  */
/* 쓰기 뒤 읽기가 순서를 지킨다.  동기 API(아래 disk_read/write_sectors)는 */
/* 먼저 큐를 비운 뒤 직접 한다: 작업자와 vCPU 가 백엔드를 동시에 부르지    */
/* 않고(host_disk 의 읽기 캐시는 락이 없다 — dev_lock 은 꺼져 있다), 순서도 */
/* 같다.  큐가 비면 원자 읽기 하나라 예전과 같은 값이다.                   */
/*                                                                     */
/* 요청 구조체와 버퍼는 «완료될 때까지» 부른 쪽이 들고 있어야 한다.        */
/* 장치 상태는 작업자가 안 만진다 — 완료는 `done` 깃발 하나로만 알리고,     */
/* 장치는 자기 스레드(vCPU)에서 그 깃발을 본다.                            */
/* ================================================================== */
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "ui/ui_toast.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/file.h>
#define DISK_IO_Q 128u                     /* > virtio-blk's write-behind slots (64) + ATA's (16) — the slots are the limit */
static pthread_mutex_t dio_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  dio_cv_work = PTHREAD_COND_INITIALIZER, dio_cv_idle = PTHREAD_COND_INITIALIZER;
static disk_io_req_t  *dio_q[DISK_IO_Q];
static UINT32          dio_head, dio_tail;
static volatile UINT32 dio_inflight;       /* 큐 + 작업 중 */
static BOOLEAN         dio_started;
/* §cd-lane — reads of this computer's own CD drive (cd_backend real) have a queue and a thread of their own: the drive may
 * spin up for seconds, and the hard disk's requests must not stand behind it.  Reads only, so no order between the two is
 * owed; disk_io_drain does not wait for them — who takes the disc away waits for its own (atapi_stage_reset ·
 * cdda_detach_backend). */
#define CD_IO_Q 16u
static pthread_cond_t  cdq_cv_work = PTHREAD_COND_INITIALIZER;
static disk_io_req_t  *cdq[CD_IO_Q];
static UINT32          cdq_head, cdq_tail;
static BOOLEAN         cdq_started;
static BOOLEAN cd_is_real(const disk_io_req_t *r) { return r->cd && ((cd_backend_t *)r->cd)->real; }

/* §hist — a request the guest had to wait for, or that failed */
static EFI_STATUS disk_hist(EFI_STATUS st, UINT32 drive, UINT64 t0, UINT64 lba, UINTN count, BOOLEAN wr)
{
    const UINT64 ms = tsc_per_us ? (tsc_rdtsc() - t0) / tsc_per_us / 1000u : 0;
    if (ms >= HIST_DISK_MS || EFI_ERROR(st))
        hist_ev(HIST_DISK, drive | (wr ? 1u << 12 : 0u) | (EFI_ERROR(st) ? 1u << 13 : 0u), (UINT32)lba, (UINT32)ms, (UINT32)count);
    return st;
}
static EFI_STATUS cd_io_do(const disk_io_req_t *r)
{
    cd_backend_t *cd = (cd_backend_t *)r->cd;
    const UINT64 t0 = tsc_rdtsc();
    if (r->cd_raw && !cd->read_raw) return EFI_UNSUPPORTED;
    return disk_hist(!r->cd_raw ? cd->read_sectors(cd, r->lba, r->count, r->buf) : cd->read_raw(cd, r->lba, r->count, r->buf),
                     0x100u, t0, r->lba, r->count, FALSE);
}

static void *cd_io_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&dio_mtx);
    for (;;) {
        while (cdq_head == cdq_tail) pthread_cond_wait(&cdq_cv_work, &dio_mtx);
        disk_io_req_t *r = cdq[cdq_head % CD_IO_Q];
        pthread_mutex_unlock(&dio_mtx);
        r->st = cd_io_do(r);
        pthread_mutex_lock(&dio_mtx);
        cdq_head++;
        __atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&dio_cv_idle);
    }
    return NULL;
}

static void dio_wait_note(UINT64 t0)
{
    if (!tsc_per_us) return;
    UINT64 us = (tsc_rdtsc() - t0) / tsc_per_us;
    g_diskio_wait_us += us;
    if (us > g_diskio_wait_max_us) g_diskio_wait_max_us = us;
}

/* §mac-events — the guest's sectors, read or written (one place per path: the async worker · the two direct calls ·
 * read_past_writes' own read) */
static void disk_ev(const emu_disk_t *disk, UINT64 lba, UINTN count, BOOLEAN wr)
{
    const evp_t p = wr ? EVP_DISK_WRITE : EVP_DISK_READ;
    if (evp_on(p)) evp_fire(p, disk_drive_bios_id(disk), (INT64)lba, (INT64)count, NULL);
}

static EFI_STATUS disk_io_do(emu_disk_t *disk, UINT64 lba, UINTN count, void *buf, BOOLEAN wr)
{
    if (!disk || !disk->param.valid) return EFI_INVALID_PARAMETER;
    if (!lba_range_ok(disk, lba, count)) return EFI_INVALID_PARAMETER;
    disk_backend_t *be = select_backend(disk);
    if (!be) return EFI_NOT_READY;
    disk_ev(disk, lba, count, wr);
    const UINT64 t0 = tsc_rdtsc();
    return disk_hist(wr ? be->write_sectors(be, lba, count, buf) : be->read_sectors(be, lba, count, buf),
                     (UINT8)disk_drive_bios_id(disk), t0, lba, count, wr);
}

static void *disk_io_main(void *arg)
{
    (void)arg;
    for (;;) {
        disk_io_req_t *r;
        pthread_mutex_lock(&dio_mtx);
        while (dio_head == dio_tail) pthread_cond_wait(&dio_cv_work, &dio_mtx);
        r = dio_q[dio_head % DISK_IO_Q];
        pthread_mutex_unlock(&dio_mtx);
        r->st = r->cd ? cd_io_do(r) : disk_io_do(r->disk, r->lba, r->count, r->buf, r->is_write);
        if (EFI_ERROR(r->st) && r->is_write)
            serial_printf("[disk-async] ★쓰기 실패 lba=%lu n=%u — 게스트는 이미 완료를 봤다\n", r->lba, (UINT64)r->count);
        pthread_mutex_lock(&dio_mtx);
        dio_head++;
        __atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&dio_inflight, 1u, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&dio_cv_idle);
        pthread_mutex_unlock(&dio_mtx);
    }
    return NULL;
}

/* 작업자를 «시작할 때» 만든다 — 링 0 VM 안(JIT 이 도는 vCPU)에서는 스레드를 못 만든다 (clone3 은 안쪽 시스템콜이 아니다). */
void disk_io_start(void)
{
    host_blockdev_flush_start();
    pthread_mutex_lock(&dio_mtx);
    if (!dio_started) {
        pthread_t t;
        if (pthread_create(&t, NULL, cd_io_main, NULL) == 0) { pthread_detach(t); cdq_started = TRUE; }
        dio_started = (pthread_create(&t, NULL, disk_io_main, NULL) == 0);
        if (dio_started) { pthread_detach(t); atexit(disk_io_drain); }   /* 종료 — 남은 쓰기를 내보낸다 */
        else serial_print("[disk-async] ★작업자 스레드를 못 만들었다 — 디스크 I/O 는 예전처럼 vCPU 에서\n");
    }
    pthread_mutex_unlock(&dio_mtx);
}

void disk_io_submit(disk_io_req_t *r)
{
    r->done = 0; r->st = EFI_SUCCESS;
    pthread_mutex_lock(&dio_mtx);
    if (!dio_started) {                         /* 스레드를 못 만들었다 — 예전처럼 그 자리에서 */
        pthread_mutex_unlock(&dio_mtx);
        r->st = r->cd ? cd_io_do(r) : disk_io_do(r->disk, r->lba, r->count, r->buf, r->is_write);
        r->done = 1;
        return;
    }
    if (cdq_started && cd_is_real(r)) {
        while (cdq_tail - cdq_head >= CD_IO_Q) pthread_cond_wait(&dio_cv_idle, &dio_mtx);
        cdq[cdq_tail++ % CD_IO_Q] = r;
        pthread_cond_signal(&cdq_cv_work);
        pthread_mutex_unlock(&dio_mtx);
        return;
    }
    while (dio_tail - dio_head >= DISK_IO_Q) pthread_cond_wait(&dio_cv_idle, &dio_mtx);   /* 가득 — 하나 빠질 때까지 */
    dio_q[dio_tail % DISK_IO_Q] = r;
    dio_tail++;
    __atomic_add_fetch(&dio_inflight, 1u, __ATOMIC_RELEASE);
    g_diskio_async_n++;
    pthread_cond_signal(&dio_cv_work);
    pthread_mutex_unlock(&dio_mtx);
    if (selfcheck_on()) diskio_report();
}

void disk_write_soon(emu_disk_t *disk, UINT64 lba, UINTN count)
{
    if (!disk || !disk->param.valid || !lba_range_ok(disk, lba, count)) return;
    disk_backend_t *be = select_backend(disk);
    if (be && be->write_soon) be->write_soon(be, lba, count);
}

BOOLEAN disk_io_done(const disk_io_req_t *r)
{
    return __atomic_load_n(&r->done, __ATOMIC_ACQUIRE) != 0;
}

void disk_io_wait(disk_io_req_t *r)
{
    if (disk_io_done(r)) return;
    UINT64 t0 = tsc_rdtsc();
    pthread_mutex_lock(&dio_mtx);
    while (!__atomic_load_n(&r->done, __ATOMIC_ACQUIRE)) pthread_cond_wait(&dio_cv_idle, &dio_mtx);
    pthread_mutex_unlock(&dio_mtx);
    dio_wait_note(t0);
}

void disk_io_drain(void)
{
    if (!__atomic_load_n(&dio_inflight, __ATOMIC_ACQUIRE)) return;
    UINT64 t0 = tsc_rdtsc();
    pthread_mutex_lock(&dio_mtx);
    while (__atomic_load_n(&dio_inflight, __ATOMIC_ACQUIRE)) pthread_cond_wait(&dio_cv_idle, &dio_mtx);
    pthread_mutex_unlock(&dio_mtx);
    dio_wait_note(t0);
}

/* A synchronous read that need not wait for the whole queue: only a queued write to the same sectors has to land first
 * (then everything is drained — the simple order).  The host-disk layer takes one request at a time under its own lock
 * (hd_io_mtx), so the worker may be inside it; the image-file layer has no such lock, so other backends drain as before. */
EFI_STATUS disk_read_past_writes(emu_disk_t *disk, UINT64 lba, UINTN count, void *buf)
{
    if (!disk || !disk->param.valid || !lba_range_ok(disk, lba, count)) return EFI_INVALID_PARAMETER;
    disk_backend_t *be = select_backend(disk);
    if (!be || !be->write_soon) return disk_read_sectors(disk, lba, count, buf);
    BOOLEAN hit = FALSE;
    if (__atomic_load_n(&dio_inflight, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&dio_mtx);
        for (UINT32 i = dio_head; i != dio_tail && !hit; i++) {
            const disk_io_req_t *r = dio_q[i % DISK_IO_Q];
            /* a CD request, or another drive on the same backend, is not compared by sector — wait for those */
            if (r->is_write) hit = !r->disk || (r->disk == disk ? lba < r->lba + r->count && r->lba < lba + count
                                                               : select_backend(r->disk) == be);
        }
        pthread_mutex_unlock(&dio_mtx);
    }
    if (hit) return disk_read_sectors(disk, lba, count, buf);
    disk_ev(disk, lba, count, FALSE);
    UINT64 t0 = tsc_rdtsc();
    EFI_STATUS st = be->read_sectors(be, lba, count, buf);
    diskio_note(t0, count);
    return st;
}

EFI_STATUS disk_read_sectors(emu_disk_t *disk, UINT64 lba,
                             UINTN count, VOID *buffer)
{
    disk_io_drain();                            /* §disk-async — 앞선 비동기 요청 «뒤» 에, 혼자서 */
    if (!disk || !disk->param.valid)
        return EFI_INVALID_PARAMETER;
    if (!lba_range_ok(disk, lba, count))
        return EFI_INVALID_PARAMETER;
    disk_backend_t *be = select_backend(disk);
    if (!be) return EFI_NOT_READY;
    disk_ev(disk, lba, count, FALSE);
    UINT64 t0 = tsc_rdtsc();
    EFI_STATUS st = disk_hist(be->read_sectors(be, lba, count, buffer), (UINT8)disk_drive_bios_id(disk), t0, lba, count, FALSE);
    diskio_note(t0, count);
    return st;
}

EFI_STATUS disk_write_sectors(emu_disk_t *disk, UINT64 lba,
                              UINTN count, const VOID *buffer)
{
    disk_io_drain();                            /* §disk-async */
    if (!disk || !disk->param.valid)
        return EFI_INVALID_PARAMETER;
    if (!lba_range_ok(disk, lba, count))
        return EFI_INVALID_PARAMETER;
    disk_backend_t *be = select_backend(disk);
    if (!be) return EFI_NOT_READY;
    disk_ev(disk, lba, count, TRUE);
    UINT64 t0 = tsc_rdtsc();
    EFI_STATUS st = disk_hist(be->write_sectors(be, lba, count, buffer), (UINT8)disk_drive_bios_id(disk), t0, lba, count, TRUE);
    diskio_note(t0, count);
    return st;
}

/* ================================================================== */
/* Slot lookup                                                          */
/* ================================================================== */

emu_disk_t *disk_find(UINT8 bios_id)
{
    for (UINTN i = 0; i < emu_disk_count; i++) {
        if (emu_disks[i].param.valid && emu_disks[i].param.bios_id == bios_id)
            return &emu_disks[i];
    }
    for (int p = 0; p < SETUP_USB_PORTS; p++)
        if (usb_disks[p].param.valid && usb_disks[p].param.bios_id == bios_id) return &usb_disks[p];
    return NULL;
}

emu_disk_t *disk_find_slot(emu_disk_kind_t kind, UINT8 topo_idx)
{
    for (UINTN i = 0; i < emu_disk_count; i++) {
        if (emu_disks[i].param.valid &&
            emu_disks[i].kind == kind &&
            emu_disks[i].topo_index == topo_idx)
            return &emu_disks[i];
    }
    return NULL;
}

/* Slot is "empty" = declared by topology but with no loaded media.
 * For FDD: no host disk bound.  For CD: cd_backend present but media
 * absent.  For HDD: no disk bound. */
static BOOLEAN slot_is_empty(const emu_disk_t *d)
{
    switch (d->kind) {
    case EMU_DISK_FDD: return d->host == NULL && d->image_drive == NULL;
    case EMU_DISK_CD:  return !d->cd_backend ||
                              !d->cd_backend->is_media_present(d->cd_backend);
    case EMU_DISK_HDD: return d->host == NULL && d->image_drive == NULL;
    default:           return TRUE;
    }
}

static emu_disk_t *cd_slot_for(cd_type_t need, const emu_disk_t *leaving);

/* ★An HDD slot whose topology NAMES a disk (an image file, a passthrough disk)
 * is never an auto-mount target, even when that disk failed to bind: filling it
 * with whatever USB disk comes along would boot the wrong C: silently — the
 * missing image is reported, the slot stays empty (DESIGN-GUEST-DISK.md). */
static emu_disk_t *slot_first_empty(emu_disk_kind_t kind)
{
    const topology_t *t = topology_get();
    for (UINTN i = 0; i < emu_disk_count; i++) {
        if (emu_disks[i].param.valid &&
            emu_disks[i].kind == kind &&
            slot_is_empty(&emu_disks[i])) {
            if (kind == EMU_DISK_HDD && t && emu_disks[i].topo_index < TOPO_MAX_HDD &&
                t->hdd[emu_disks[i].topo_index].id_type != HDD_IDENTITY_NONE)
                continue;
            if (kind == EMU_DISK_CD && t && t->cd[emu_disks[i].topo_index].none) continue;      /* Media = (none) */
            return &emu_disks[i];
        }
    }
    return NULL;
}

/* ================================================================== */
/* Pass 1: build empty slots from topology                             */
/* ================================================================== */

static emu_disk_t *slot_alloc(emu_disk_kind_t kind, UINT8 topo_idx)
{
    if (emu_disk_count >= MAX_EMU_DISKS) return NULL;
    emu_disk_t *d = &emu_disks[emu_disk_count++];
    /* Zero-initialize rather than naming every field — keeps us honest
     * if emu_disk_t grows. */
    for (UINTN i = 0; i < sizeof(*d); i++) ((UINT8 *)d)[i] = 0;
    d->kind        = kind;
    d->topo_index  = topo_idx;
    d->param.valid = TRUE;
    d->param.bios_id = bios_id_for(kind, topo_idx);
    return d;
}

static void build_slots_from_topology(const topology_t *t)
{
    /* FDD: any slot with type != NONE.  CHS/size filled when media
     * inserted. */
    for (UINTN i = 0; i < TOPO_MAX_FDD; i++) {
        if (t->fdd[i].type == FDD_TYPE_NONE) continue;
        emu_disk_t *d = slot_alloc(EMU_DISK_FDD, (UINT8)i);
        if (!d) return;
        d->param.block_size = 512;
    }

    /* HDD: every present slot. */
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++) {
        if (!t->hdd[i].present || TOPO_POS_IS_USB(t->hdd[i].ide)) continue;   /* USB: usb_disks (§usb-live) */
        emu_disk_t *d = slot_alloc(EMU_DISK_HDD, (UINT8)i);
        if (!d) return;
        d->param.block_size = 512;
    }

    /* CD: every present slot becomes an ATAPI drive with empty-tray
     * backend; auto-mount may replace cd_backend on pass 3. */
    for (UINTN i = 0; i < TOPO_MAX_CD; i++) {
        if (!t->cd[i].present) continue;
        emu_disk_t *d = slot_alloc(EMU_DISK_CD, (UINT8)i);
        if (!d) return;
        d->param.block_size = CD_SECTOR_SIZE;
        d->cd_backend = cd_backend_create_empty();
        d->cd_type    = t->cd[i].type;
    }
}

cd_type_t disk_cd_drive_type(const cd_backend_t *cd)
{
    for (UINTN i = 0; cd && i < emu_disk_count; i++)
        if (emu_disks[i].kind == EMU_DISK_CD && emu_disks[i].cd_backend == cd) return emu_disks[i].cd_type;
    return CD_TYPE_CD;
}

/* ================================================================== */
/* Pass 2: bind persistent (HDD) identities                            */
/* ================================================================== */

static int mem_eq(const UINT8 *a, const UINT8 *b, UINTN n)
{
    for (UINTN i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

/* A whole image file (topology `image =`) — the guest's disk, opened through the
 * same block backend as a passthrough disk (DESIGN-GUEST-DISK.md).  A missing file
 * leaves the slot EMPTY, loudly: handing over some other disk instead would be the
 * silent wrong disk.
 *
 * Where it lives (DESIGN-INSTALL-LAYOUT.md §머신 = 설정 · 디스크 = 공유 풀): a bare
 * name is in the shared pool (meta_pool_dir — the install folder's disks/), a volume
 * reference (`mbr:…` · `gpt:…`) is a file on another host volume. */
const char *disk_pool_dir(void) { return meta_pool_dir(); }

BOOLEAN disk_image_is_ref(const char *image)
{
    const char *c = image ? strchr(image, ':') : NULL;
    const char *s = image ? strchr(image, '/') : NULL;
    return c && (!s || c < s);
}

BOOLEAN disk_image_host_path(const char *image, char *out, UINTN cap, BOOLEAN writable)
{
    out[0] = 0;
    if (!image || !image[0]) return FALSE;
    if (image[0] == '/') { snprintf(out, cap, "%s", image); return TRUE; }
    if (disk_image_is_ref(image)) {
        if (EFI_ERROR(fs_ref_host_path_rw(image, out, cap, writable))) { out[0] = 0; return FALSE; }
        return TRUE;
    }
    const char *dir = disk_pool_dir();
    if (!dir || !dir[0]) return FALSE;
    return snprintf(out, cap, "%s/%s", dir, image) < (int)cap;
}

/* ---- §vhd-tail — a leftover of OS Adapter Disks on Windows ----------------------
 * Windows attaches a raw image as a FIXED VHD = the raw bytes + a 512-byte footer
 * («conectix» cookie) that the mounter appends for the mount and cuts off again at
 * the unmount (DESIGN-INSTALL-LAYOUT.md §이미지 마운트 · 사용자 11-25).  Windows
 * shut down while mounted leaves it: one extra sector at the end, which would grow
 * the guest's disk by a sector — cut off here, before the size is taken.  Only an
 * exact footer (cookie · «osa » creator · its current size = the rest of the file). */
static void disk_image_drop_vhd_footer(const char *path, UINTN topo)
{
    struct stat st;
    if (stat(path, &st) || st.st_size < 1024 || (st.st_size & 511)) return;
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    unsigned char f[512];
    if (pread(fd, f, sizeof f, st.st_size - 512) == (ssize_t)sizeof f && !memcmp(f, "conectix", 8) &&
        !memcmp(f + 28, "osa ", 4)) {
        uint64_t cur = 0;
        for (int i = 0; i < 8; i++) cur = cur << 8 | f[48 + i];
        if (cur == (uint64_t)st.st_size - 512 && ftruncate(fd, st.st_size - 512) == 0)
            serial_printf("  [IMG-HDD] hdd.%d: %a — a VHD footer left by a Windows mount cut off (§vhd-tail)\n",
                          (INT64)topo, path);
    }
    close(fd);
}

/* ---- §pool-lock — one machine at a time on a hard disk image ------------------
 * flock(LOCK_EX | LOCK_NB) on a descriptor of our own, held for the life of the
 * process (O_CLOEXEC: a reset's re-exec drops it and the new image takes it again).
 * A read-only image (a library disk) is shared (LOCK_SH).  Advisory: it keeps two
 * of OUR processes off one image — the dev-box's two runs, the Picker's file tools —
 * not another program. */
#define DISK_LOCKS 16
static struct { char path[TOPO_PATH_MAX + 512]; int fd; } g_lock[DISK_LOCKS];
static char g_lock_refused[160], g_lock_holder[64];

static int lock_find(const char *path)
{
    for (int i = 0; i < DISK_LOCKS; i++)
        if (g_lock[i].path[0] && !strcmp(g_lock[i].path, path)) return i;
    return -1;
}

/* 0 = ours now (or already) · EWOULDBLOCK = another process holds it · other errno. */
static int disk_image_lock(const char *path)
{
    if (lock_find(path) >= 0) return 0;
    int slot = -1;
    for (int i = 0; i < DISK_LOCKS && slot < 0; i++) if (!g_lock[i].path[0]) slot = i;
    BOOLEAN rw = access(path, W_OK) == 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno;
    if (flock(fd, (rw ? LOCK_EX : LOCK_SH) | LOCK_NB)) {
        int e = errno;
        close(fd);
        return e == EAGAIN ? EWOULDBLOCK : e;
    }
    if (slot < 0) { close(fd); return 0; }          /* table full: unguarded, as before */
    snprintf(g_lock[slot].path, sizeof g_lock[slot].path, "%s", path);
    g_lock[slot].fd = fd;
    return 0;
}

static void disk_image_unlock(const char *path)     /* §usb-live — an image let go while we run */
{
    int i = lock_find(path);
    if (i < 0) return;
    close(g_lock[i].fd);
    g_lock[i].path[0] = 0;
}

BOOLEAN disk_image_busy_elsewhere(const char *path)
{
    if (!path || !path[0] || lock_find(path) >= 0) return FALSE;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return FALSE;
    BOOLEAN busy = flock(fd, LOCK_EX | LOCK_NB) != 0 && (errno == EWOULDBLOCK || errno == EAGAIN);
    close(fd);                                      /* drops the probe lock if it took one */
    return busy;
}

/* the same, a disk THIS program runs on counted too (§multi: the switcher starts a machine from inside another) */
BOOLEAN disk_image_busy(const char *path) { return path && path[0] && (lock_find(path) >= 0 || disk_image_busy_elsewhere(path)); }

const char *disk_lock_refused(void) { return g_lock_refused; }
const char *disk_lock_holder(void)  { return g_lock_holder; }

static void bind_hdd_image(emu_disk_t *slot, const hdd_slot_t *topo_slot)
{
    const char *dir = disk_pool_dir();
    char path[TOPO_PATH_MAX + 512];
    if (!disk_image_host_path(topo_slot->image, path, sizeof path, TRUE)) {
        serial_printf("  [IMG-HDD] hdd.%d: image '%a' (pool %a) — cannot resolve, slot left EMPTY\n",
                      (INT64)slot->topo_index, topo_slot->image, dir ? dir : "(unset)");
        return;
    }

    /* disk_reload re-binds; reuse the entry this path already has. */
    host_disk_t *hd = NULL;
    for (UINTN i = 0; i < host_disk_count() && !hd; i++) {
        host_disk_t *h = host_disk_get(i);
        const char *hp = h ? host_disk_blockdev_path(h) : NULL;
        if (h && h->present && h->is_guest_image && hp && strcmp(hp, path) == 0)
            hd = h;
    }
    if (!hd) {
        int e = access(path, F_OK) ? 0 : disk_image_lock(path);
        if (e == EWOULDBLOCK) {
            const char *b = strrchr(path, '/');
            char who[64];
            disk_pool_holder(path, who, sizeof who);       /* its .osaw says who (§pool-gen) */
            serial_printf("  [IMG-HDD] ★hdd.%d: %a is in use by %a (locked) — slot left EMPTY\n",
                          (INT64)slot->topo_index, path, who[0] ? who : "another machine");
            if (!g_lock_refused[0])
                snprintf(g_lock_refused, sizeof g_lock_refused, "%s", b ? b + 1 : path);
            if (!g_lock_holder[0])
                snprintf(g_lock_holder, sizeof g_lock_holder, "%s", who);
            return;
        }
        if (e) serial_printf("  [IMG-HDD] hdd.%d: lock %a failed (%a) — attached unguarded\n",
                             (INT64)slot->topo_index, path, strerror(e));
        disk_image_drop_vhd_footer(path, slot->topo_index);
        /* §run-cow — a dev-harness run image (tools/wnew.sh · run-guest-images.sh RUN_GUEST_COW=1): <path>.cowbase names a
         *   read-only base (the expanded master in build/osad-cache), the guest's writes go to <path>.cow.data / .map
         *   (§lib-cow), and <path> itself is only a stand-in (lock · .osaw · the name Setup shows).  On a Windows HDD a
         *   4 GB per-run copy took ~60 s; reset = delete the overlay (the harness does it at open). */
        char base[TOPO_PATH_MAX + 512] = "";
        {   char side[TOPO_PATH_MAX + 520];
            snprintf(side, sizeof side, "%s.cowbase", path);
            FILE *f = fopen(side, "rb");
            if (f) {
                if (!fgets(base, sizeof base, f)) base[0] = 0;
                fclose(f);
                for (size_t n = strlen(base); n && (base[n - 1] == '\n' || base[n - 1] == '\r' || base[n - 1] == ' '); n--) base[n - 1] = 0;
            }
        }
        char ovl[TOPO_PATH_MAX + 520];
        if (base[0]) {
            snprintf(ovl, sizeof ovl, "%s.cow", path);
            host_blockdev_set_next_cow(ovl);
            hd = host_disk_register_guest_image(base);
            host_blockdev_set_next_cow(NULL);
            if (hd) {
                host_blockdev_set_path(hd, path);
                serial_printf("  [IMG-HDD] hdd.%d: %a = base %a + overlay %a.data (§run-cow)\n",
                              (INT64)slot->topo_index, path, base, ovl);
            }
        } else if (ro_volume_overlay(path, ovl, sizeof ovl)) {   /* §ro-run — the host volume is read-only: writes go to RAM */
            host_blockdev_set_next_cow(ovl);
            hd = host_disk_register_guest_image(path);
            host_blockdev_set_next_cow(NULL);
            serial_printf("  [IMG-HDD] hdd.%d: %a is on a read-only volume — writes in RAM (§ro-run)\n",
                          (INT64)slot->topo_index, path);
        } else
            hd = host_disk_register_guest_image(path);
    }
    if (!hd) {
        serial_printf("  [IMG-HDD] hdd.%d: image '%a' (pool %a) — cannot open,"
                      " slot left EMPTY\n", (INT64)slot->topo_index, path,
                      dir ? dir : "(unset)");
        return;
    }
    slot->host                = hd;
    slot->param.total_sectors = hd->total_sectors;
    image_disk_geometry(hd, &slot->param);
    disk_pool_attach(pool_idx(slot), path, hd);  /* §pool-gen — its .osaw write history */
    serial_printf("  [IMG-HDD] %x: %a — %d MB (CHS %d/%d/%d)\n",
                  (UINT64)slot->param.bios_id, path,
                  (INT64)(slot->param.total_sectors / 2048),
                  (INT64)slot->param.cylinders,
                  (INT64)slot->param.heads,
                  (INT64)slot->param.sectors_per_track);
}

/* Never host and guest on one disk at once: a disk the host is using (mounted,
 * held by dm/LVM, swap) is not handed to the guest raw — the slot stays EMPTY,
 * loudly, rather than two kernels writing the same sectors.  Setup refuses the
 * assignment in the first place; this catches a saved topology / ini that names
 * a disk the host has since started using. */
static BOOLEAN passthrough_refused(const emu_disk_t *slot, host_disk_t *hd)
{
    char why[160];
    if (!host_disk_host_in_use(hd, why, sizeof why)) {
        if (runreg_claim_disk(host_disk_blockdev_path(hd))) return FALSE;       /* §multi */
        snprintf(why, sizeof why, "another running machine has it");
    }
    serial_printf("  [HDD] ★ hdd.%d: passthrough of %a refused — %a; slot left EMPTY\n",
                  (INT64)slot->topo_index, hd->model, why);
    return TRUE;
}

static void bind_hdd_mbr(emu_disk_t *slot, const hdd_slot_t *topo_slot)
{
    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *hd = host_disk_get(i);
        if (!hd || !hd->present || hd->is_host_disk || hd->is_guest_image) continue;
        if (!disk_slot_names(hd, topo_slot)) continue;               /* the first of several alike wins */
        if (is_usb_slot(slot) && disk_host_guest_bound(hd, NULL, NULL)) continue;
        if (passthrough_refused(slot, hd)) return;
        slot->host                = hd;
        slot->param.total_sectors = hd->total_sectors;
        if (!host_bpb_geometry(hd, &slot->param))
            synthesize_hdd_geometry(&slot->param);
        serial_printf("  [HDD] %x: %s (%d MB)\n",
                      (UINT64)slot->param.bios_id,
                      hd->model,
                      (INT64)((hd->total_sectors * 512) / (1024 * 1024)));
        return;
    }
}

/* Whole-disk passthrough of a GPT disk (e.g. an ext4/NTFS data disk — never our
 * own boot disk).  Mirrors bind_hdd_mbr but matches
 * on the GPT disk-GUID: GPT protective MBRs share a zero signature, so the MBR
 * path can't disambiguate them. */
static void bind_hdd_gpt_disk(emu_disk_t *slot, const hdd_slot_t *topo_slot)
{
    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *hd = host_disk_get(i);
        if (!hd || !hd->present || hd->is_host_disk || hd->is_guest_image) continue;
        if (!disk_slot_names(hd, topo_slot)) continue;
        if (is_usb_slot(slot) && disk_host_guest_bound(hd, NULL, NULL)) continue;
        if (passthrough_refused(slot, hd)) return;
        slot->host                = hd;
        slot->param.total_sectors = hd->total_sectors;
        if (!host_bpb_geometry(hd, &slot->param))
            synthesize_hdd_geometry(&slot->param);
        serial_printf("  [HDD-GPT] %x: %s (%d MB)\n",
                      (UINT64)slot->param.bios_id,
                      hd->model,
                      (INT64)((hd->total_sectors * 512) / (1024 * 1024)));
        return;
    }
}

static void bind_hdd_persistent(const topology_t *t)
{
    for (UINTN i = 0; i < TOPO_MAX_HDD; i++) {
        if (!t->hdd[i].present) continue;
        emu_disk_t *slot = disk_find_slot(EMU_DISK_HDD, (UINT8)i);
        if (!slot) continue;
        const hdd_slot_t *s = &t->hdd[i];

        if (s->id_type == HDD_IDENTITY_IMAGE) {
            bind_hdd_image(slot, s);
        } else if (s->id_type == HDD_IDENTITY_MBR) {
            bind_hdd_mbr(slot, s);
        } else if (s->id_type == HDD_IDENTITY_GPT_DISK) {
            bind_hdd_gpt_disk(slot, s);
        }
        /* HDD_IDENTITY_NONE → empty, and it stays empty: an HDD slot never
         * auto-mounts (2026-11-18 user — a USB disk becomes a hard disk only by
         * passthrough, Setup ▶ Storage ▶ Source). */
    }
}

/* ================================================================== */
/* Pass 3: auto-mount external USB media into empty slots              */
/* ================================================================== */

/* Classify all USB host disks once and cache the result on host_disk_t.
 * Runs before automount_usb so the fields are available to:
 *   - automount_usb (avoids re-reading the BPB/PVD).
 *   - Setup's IDE-slot enumerator (suppresses floppy/CD-class sticks
 *     from the HDD passthrough list).
 * Non-USB disks and GPT disks stay FALSE — GPT is identity-bound and
 * never enters the auto-mount classification fork. */
void disk_classify_host_disk(host_disk_t *hd)
{
    hd->looks_floppy      = FALSE;
    hd->floppy_cmos_type  = 0;
    hd->looks_cd          = FALSE;
    if (!hd->is_usb || hd->is_gpt) return;           /* removable-USB intent (set at enum) */
    drive_param_t tmp = { 0 };
    UINT8 ct = 0;
    if (host_looks_like_floppy(hd, &tmp, &ct)) {
        hd->looks_floppy     = TRUE;
        hd->floppy_cmos_type = ct;
    } else if (host_looks_like_cd(hd))
        hd->looks_cd = TRUE;
}

static void classify_all_host_disks(void)
{
    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *hd = host_disk_get(i);
        if (hd && hd->present) disk_classify_host_disk(hd);
    }
}

/* Single-disk version of the automount routing — used by both boot-time
 * automount_usb() (which loops over all host disks) and the hot-plug
 * cascade (disk_handle_usb_attached, single device only). */
static BOOLEAN automount_one_usb(host_disk_t *hd,
                                 BOOLEAN allow_floppy, BOOLEAN allow_cd)
{
    if (!hd || !hd->present) return FALSE;
    if (!hd->is_usb) return FALSE;   /* removable-USB intent (set at enum) */
    if (disk_host_guest_bound(hd, NULL, NULL)) return FALSE;   /* a slot named it (passthrough identity) */
    if (hd->is_gpt) return FALSE;
    if (usb_auto_hidden(hd)) { serial_printf("  [usb] %a: hidden from this machine\n", hd->model); return FALSE; }   /* §usb-list */

    drive_param_t tmp = { 0 };

    if (allow_floppy && hd->looks_floppy &&
        host_looks_like_floppy(hd, &tmp, NULL)) {
        emu_disk_t *slot = find_fdd_slot_for_media(hd->floppy_cmos_type);
        if (slot) {
            slot->host                    = hd;
            slot->param.block_size        = 512;
            slot->param.total_sectors     = hd->total_sectors;
            slot->param.cylinders         = tmp.cylinders;
            slot->param.heads             = tmp.heads;
            slot->param.sectors_per_track = tmp.sectors_per_track;
            serial_printf("  [FDD] %x: %s (%d KB)\n",
                          (UINT64)slot->param.bios_id, hd->model,
                          (INT64)(hd->total_sectors / 2));
            return TRUE;
        }
        serial_printf("  [floppy->HDD] %s (%d KB) — no matching FDD slot\n",
                      hd->model, (INT64)(hd->total_sectors / 2));
        /* fall through */
    }

    if (allow_cd && hd->looks_cd) {
        emu_disk_t *slot = cd_slot_for(hd->total_sectors / 4 >= DVD_MIN_SECTORS ? CD_TYPE_DVD : CD_TYPE_CD, NULL);
        if (!slot) slot = slot_first_empty(EMU_DISK_CD);            /* one whose image is missing */
        if (slot) {
            cd_backend_t *cdb = cd_backend_create_iso(hd);
            if (cdb) {
                /* Bind the host_disk back-pointer too — describe_emu_disk
                 * uses host->present as the "(auto)" cue, matching what
                 * the floppy auto-mount path already does and what the
                 * CD Media row's right-pane help text promises. */
                slot->host                = hd;
                slot->cd_backend          = cdb;
                slot->param.block_size    = CD_SECTOR_SIZE;
                slot->param.total_sectors = cdb->sector_count;
            }
            serial_printf("  [CD]  %x: %s (%d MB)\n",
                          (UINT64)slot->param.bios_id, hd->model,
                          (INT64)((hd->total_sectors * 512) / (1024 * 1024)));
            return TRUE;
        }
        serial_printf("  [unbound] CD %s — no empty CD slot\n", hd->model);
    }

    /* No HDD fallback (2026-11-18 user): a USB disk that is neither a floppy nor a
     * CD goes to no slot by itself — the user passes it through to an HDD slot in
     * Setup ▶ Storage ▶ Source, and an ini names it (`<slot>_target`, config.py
     * writes its identity).  An HDD slot filling itself from whatever is plugged in
     * made «(empty)» mean «whatever USB disk is there». */
    serial_printf("  [unbound] USB disk %s (%d MB) — HDD slots take a disk only by passthrough\n",
                  hd->model,
                  (INT64)((hd->total_sectors * 512) / (1024 * 1024)));
    return FALSE;
}

/* Iterate host disks, classify, and drop into the first matching empty
 * slot.  Classification order (floppy → CD → HDD) is content-based:
 * a stick with a standard floppy format wins floppy; a stick with an
 * ISO 9660 PVD wins CD; everything else falls through to HDD.
 *
 * Policy gates (setup_cfg_t):
 *   usb_auto_mount  = master.  OFF → no USB enters any slot.
 *   usb_auto_floppy = sub.  OFF → looks_floppy USB goes to no slot (HDD slots never auto-mount).
 *   usb_auto_cd     = sub.  OFF → looks_cd     USB goes to no slot.
 * Already-bound USBs are not re-examined; toggles take effect at boot. */
/* §cd-live — this computer's own CD/DVD drive (host/disk_optical.c) in the guest's CD drive: DESIGN-DEVICE-OPTIONS.md §1.4.
 * A disc takes the first CD slot that is empty; an image that is in wins, and the disc goes in when it is taken out.  The
 * backend stays in its slot from then on — the disc behind it comes and goes, and the drive itself with it — until an image
 * is put there. */
static emu_disk_t *optical_slot(void)
{
    for (UINTN i = 0; i < emu_disk_count; i++)
        if (emu_disks[i].param.valid && emu_disks[i].kind == EMU_DISK_CD && emu_disks[i].cd_backend && emu_disks[i].cd_backend->real)
            return &emu_disks[i];
    return NULL;
}

BOOLEAN disk_has_cd_slot(void)
{
    for (UINTN i = 0; i < emu_disk_count; i++)
        if (emu_disks[i].param.valid && emu_disks[i].kind == EMU_DISK_CD) return TRUE;
    return FALSE;
}

/* What is in this CD slot by itself — the disc of the real drive, a USB stick with a CD on it: its name, or FALSE. */
BOOLEAN disk_cd_auto_name(UINT8 slot, char *out, UINT32 cap)
{
    const emu_disk_t *d = disk_find_slot(EMU_DISK_CD, slot);
    if (d && d->host && d->host->present) {
        snprintf(out, cap, "%s", d->host->model);
        for (size_t n = strlen(out); n && out[n - 1] == ' '; ) out[--n] = 0;
        return out[0] != 0;
    }
    if (!d || !d->cd_backend || !d->cd_backend->real || !d->cd_backend->is_media_present(d->cd_backend)) return FALSE;
    snprintf(out, cap, "%s", d->cd_backend->label);
    return TRUE;
}

/* The first CD slot whose Media is (auto) with nothing in it (not (none), nor an image that is not there now keeps its place: it is
 * what the menu shows, and it may come — disk_media_retry_missing). */
static BOOLEAN cd_slot_free(const emu_disk_t *d)
{
    const topology_t *t = topology_get();
    return t && d->param.valid && d->kind == EMU_DISK_CD && slot_is_empty(d) && !t->cd[d->topo_index].image[0] && !t->cd[d->topo_index].none;
}

/* The one a disc goes into (user 12-29): the first that can do all the disc is for — read a DVD, write — else the first.
 * `leaving` = a slot that counts as free: the disc in it is the one that went. */
static emu_disk_t *cd_slot_for(cd_type_t need, const emu_disk_t *leaving)
{
    emu_disk_t *first = NULL;
    for (UINTN i = 0; i < emu_disk_count; i++) {
        emu_disk_t *d = &emu_disks[i];
        if (d != leaving && !cd_slot_free(d)) continue;
        if (d->cd_type >= need) return d;
        if (!first) first = d;
    }
    return first;
}

static emu_disk_t *optical_slot_for_disc(const emu_disk_t *leaving)
{
    emu_disk_t *d = cd_slot_for(host_optical_needs(), leaving);
    return d && host_optical_blank() && d->cd_type != CD_TYPE_WRITER ? NULL : d;     /* a blank disc is nothing to a drive that only reads */
}

BOOLEAN disk_cd_tray(const struct cd_backend *cd, BOOLEAN open)
{
    const emu_disk_t *d = optical_slot();
    if (!cd) return FALSE;
    if (!d || slot_is_empty(d)) {                       /* none in: an empty drive opens too, whichever it is */
        d = NULL;
        for (UINTN i = 0; i < emu_disk_count; i++) if (emu_disks[i].cd_backend == cd && cd_slot_free(&emu_disks[i])) d = &emu_disks[i];
    }
    if (!d || d->cd_backend != cd) return FALSE;
    host_optical_tray(open);
    return TRUE;
}

static BOOLEAN optical_into(emu_disk_t *d)
{
    if (d->cd_backend && d->cd_backend->real) cd_backend_optical_adopt(d->cd_backend);
    else {
        if (d->cd_backend) cd_backend_destroy(d->cd_backend);       /* the empty tray */
        d->cd_backend = cd_backend_create_optical();
        if (!d->cd_backend) d->cd_backend = cd_backend_create_empty();
        if (!d->cd_backend) return FALSE;
    }
    d->param.block_size    = CD_SECTOR_SIZE;
    d->param.total_sectors = d->cd_backend->sector_count;
    return d->cd_backend->is_media_present(d->cd_backend);
}

/* The machine is being put together: a disc that is in already. */
static void bind_host_optical(void)
{
    if (!disk_has_cd_slot()) return;
    BOOLEAN writer = FALSE;
    for (UINTN i = 0; i < emu_disk_count; i++) writer |= emu_disks[i].kind == EMU_DISK_CD && emu_disks[i].cd_type == CD_TYPE_WRITER;
    host_optical_start(writer);
    emu_disk_t *d = host_optical_present() ? optical_slot_for_disc(NULL) : NULL;
    if (d) { (void)host_optical_take_change(); (void)optical_into(d); }
}

/* What is in the drive changes under the guest: to the real drive's disc (`disc`), or to an empty tray of its own. */
static BOOLEAN optical_swap(const topology_t *t, emu_disk_t *d, BOOLEAN disc)
{
    const UINT8 ide = (UINT8)t->cd[d->topo_index].ide, channel = ide / 2, drive = ide % 2;
    const BOOLEAN on_ata = ide <= IDE_SECONDARY_SLAVE;      /* §virtio-scsi — else a virtio-scsi target */
    BOOLEAN in = FALSE;
    cdda_detach_backend(d->cd_backend);
    if (on_ata) ata_cd_media_pulled(channel, drive);
    disk_io_drain();
    if (disc) in = optical_into(d);
    else {
        cd_backend_t *old = d->cd_backend;
        d->cd_backend = cd_backend_create_empty();
        d->param.total_sectors = 0;
        cd_backend_destroy(old);
    }
    if (on_ata) ata_dev_attach(channel, drive, d);
    else if (TOPO_POS_IS_VSCSI(ide)) virtio_scsi_media_changed(TOPO_POS_VSCSI_INDEX(ide));
    hist_ev(HIST_STATE, HIST_ST_CD, (UINT32)d->topo_index * 2u + (in ? 1u : 0u), 0, 0);
    return in;
}

/* BSP timer: a disc went in or out.  The same steps as disk_media_insert_cd_live, on the vCPU
 * (guest stopped between instructions). */
static void optical_poll(void *arg, UINT64 sched)
{
    (void)arg; (void)sched;
    const topology_t *t = topology_get();
    char msg[128];
    if (host_optical_take_refusal(msg, sizeof msg)) ui_toast_show(msg);
    if (host_optical_packet_busy()) return;                 /* §cd-pass — the drive is on a command of the guest's */
    const BOOLEAN change = host_optical_take_change();
    emu_disk_t *d = optical_slot();
    if (!t || (d && !change)) return;
    if (d && host_optical_same_disc()) {     /* written to: a new TOC, not a new disc */
        disk_io_drain();
        (void)optical_into(d);
        return;
    }
    if (d && host_optical_present() && optical_slot_for_disc(d) != d) {     /* another disc, and there is a better drive for it (or none) */
        (void)optical_swap(t, d, FALSE);
        d = NULL;
    }
    if (!d) {
        if (!host_optical_present()) return;
        d = optical_slot_for_disc(NULL);
        if (!d) {
            char who[40];
            if (change && host_optical_blank() && cd_slot_for(CD_TYPE_CD, NULL)) {      /* a drive is free, but only to read */
                snprintf(msg, sizeof msg, "The CD/DVD Writer has a disc in: the blank disc in the real drive waits");
                serial_printf("[optical] %a\n", msg);
                ui_toast_show(msg);
                return;
            }
            for (UINT8 i = 0; change && i < TOPO_MAX_CD; i++) {
                if (!disk_find_slot(EMU_DISK_CD, i) || t->cd[i].none) continue;     /* (none): asked for — nothing to say */
                if (disk_cd_auto_name(i, who, sizeof who)) snprintf(msg, sizeof msg, "The CD drive is taken by %s: the disc in the real drive waits", who);
                else snprintf(msg, sizeof msg, "The CD drive has an image in: eject it to use the disc in the real drive");
                serial_printf("[optical] %a\n", msg);
                ui_toast_show(msg);
                break;
            }
            return;
        }
    }
    const BOOLEAN in = optical_swap(t, d, TRUE);
    if (in) snprintf(msg, sizeof msg, "CD drive: %s", d->cd_backend->label);
    else    snprintf(msg, sizeof msg, "CD drive: no disc");
    serial_printf("[optical] %a\n", msg);
    ui_toast_show(msg);
}

void disk_optical_start(void)
{
    if (disk_has_cd_slot()) timer_register_bsp(optical_poll, NULL, 500000u);
}

static void automount_usb(void)
{
    const setup_cfg_t *scfg = setup_cfg_get();
    if (scfg && !scfg->usb_auto_mount) {
        serial_print("  [usb] auto-mount disabled by policy\n");
        return;
    }
    BOOLEAN allow_floppy = !scfg || scfg->usb_auto_floppy;
    BOOLEAN allow_cd     = !scfg || scfg->usb_auto_cd;

    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *hd = host_disk_get(i);
        if (!hd || !hd->present) continue;
        automount_one_usb(hd, allow_floppy, allow_cd);
    }
}



/* ================================================================== */
/* Image-floppy density classification                                 */
/* ================================================================== */

/* Trailing-metadata tolerance.  Imaging tools of the era — and the archives
 * that redistribute their output — append a small text tag AFTER the media
 * image.  The 한글 MS-DOS 6.2 set circulated by the Korean VM community carries
 * a 1 KiB footer:
 *     [FileVersion 003] [Description dos6.2] [SectorsPerTrack 18] [Tracks 80]
 *     [TotalBytes 1457664] [FreeBytes 350208] [Checksum 0xa13c81ca]
 * so the file is 2882 sectors where the media is 2880.  Classifying by FILE
 * SIZE alone rejects those images outright even though every media byte is
 * intact — an emulator that cannot load the images its users actually have is
 * broken regardless of who appended the bytes.
 *
 * So: exact size still wins, and when it doesn't match we ask the media to
 * describe itself.  A BPB in sector 0 that self-reports one of our formats
 * (512 B sectors, matching spt/heads/total, 0x55AA) pins the geometry, and we
 * then expose EXACTLY that format's sector count — the trailer stays outside
 * the guest-visible media, so a guest write can never reach it (it goes stale,
 * which is the imaging tool's field to care about, not ours).  The excess is
 * bounded so a hard-disk image whose first sector happens to carry a floppy
 * BPB can't slip through as a diskette. */
#define FLOPPY_TRAILER_MAX_BYTES  (64u * 1024u)

static UINT16 bpb_u16(const UINT8 *p, UINTN off)
{
    return (UINT16)((UINT16)p[off] | ((UINT16)p[off + 1] << 8));
}

/* Pick the standard format an image belongs to.  `boot` is sector 0 (NULL when
 * the caller has only a size — then only the exact-size rule applies). */
static const floppy_format_t *floppy_format_of(UINT64 size_bytes,
                                               const UINT8 *boot)
{
    if ((size_bytes & 0x1FF) == 0) {
        UINT64 sectors = size_bytes / 512;
        for (UINTN i = 0; i < NUM_FLOPPY_FORMATS; i++)
            if (floppy_formats[i].total_sectors == sectors)
                return &floppy_formats[i];
    }

    if (!boot) return NULL;
    if (boot[510] != 0x55 || boot[511] != 0xAA) return NULL;
    if (bpb_u16(boot, 0x0B) != 512) return NULL;          /* bytes/sector */

    UINT16 spt   = bpb_u16(boot, 0x18);
    UINT16 heads = bpb_u16(boot, 0x1A);
    UINT16 tot   = bpb_u16(boot, 0x13);                    /* total sectors (<64K) */

    for (UINTN i = 0; i < NUM_FLOPPY_FORMATS; i++) {
        const floppy_format_t *f = &floppy_formats[i];
        if (spt != f->sectors_per_track || heads != f->heads ||
            tot != f->total_sectors)
            continue;
        UINT64 media = (UINT64)f->total_sectors * 512u;
        if (size_bytes < media) return NULL;               /* truncated — reject */
        if (size_bytes - media > FLOPPY_TRAILER_MAX_BYTES) return NULL;
        return f;
    }
    return NULL;
}

/* Match a raw image against the standard floppy formats.  `boot512` is the
 * image's first sector when the caller can read it (NULL = size-only match). */
fdd_type_t disk_image_floppy_type(UINT64 size_bytes, const UINT8 *boot512)
{
    const floppy_format_t *f = floppy_format_of(size_bytes, boot512);
    return f ? (fdd_type_t)f->cmos_type : FDD_TYPE_NONE;
}

/* Recover CHS for a floppy image of recognized density.  Returns FALSE
 * if the image matches no standard format. */
static BOOLEAN image_floppy_geometry(UINT64 size_bytes, const UINT8 *boot512,
                                     drive_param_t *p)
{
    const floppy_format_t *f = floppy_format_of(size_bytes, boot512);
    if (!f) return FALSE;
    p->cylinders         = f->cylinders;
    p->heads             = f->heads;
    p->sectors_per_track = f->sectors_per_track;
    p->total_sectors     = f->total_sectors;
    p->block_size        = 512;
    return TRUE;
}

/* Read sector 0 of an image-backed disk into `buf` (512 B).  Returns NULL on
 * any failure so callers degrade to the size-only rule. */
static const UINT8 *image_boot_sector(image_disk_t *im, UINT8 *buf)
{
    if (!im || !buf) return NULL;
    if (im->base.total_sectors == 0) return NULL;
    if (EFI_ERROR(im->base.read_sectors(&im->base, 0, 1, buf))) return NULL;
    return buf;
}

/* ================================================================== */
/* Topology image auto-mount (boot path)                                */
/*                                                                      */
/* Run after USB auto-mount so user-configured images take precedence    */
/* over auto-mounted host media in the same slot — auto-mount fills      */
/* the slot, mount_topology_images replaces it.                          */
/* ================================================================== */

static BOOLEAN g_miss_fdd[TOPO_MAX_FDD], g_miss_cd[TOPO_MAX_CD];      /* named, but its volume was not here at the start */

static void mount_topology_images(const topology_t *t)
{
    /* Floppy slots */
    for (UINTN i = 0; i < TOPO_MAX_FDD; i++) {
        if (t->fdd[i].image[0] == 0) continue;
        emu_disk_t *d = disk_find_slot(EMU_DISK_FDD, (UINT8)i);
        if (!d) continue;

        /* Take a working copy — fs_volume_open_by_ref mutates in place. */
        char buf[TOPO_PATH_MAX];
        UINTN k = 0;
        while (t->fdd[i].image[k] && k + 1 < sizeof(buf)) {
            buf[k] = t->fdd[i].image[k]; k++;
        }
        buf[k] = 0;

        fs_volume_t *vol = NULL;
        const char  *path = NULL;
        /* Floppy media are writable: the guest formats / writes them back
         * (e.g. Win3.1 Setup rewriting SETUP.INI on its control disk). */
        EFI_STATUS s = fs_volume_open_by_ref(buf, &vol, &path, TRUE);
        if (EFI_ERROR(s)) {
            serial_printf("  [FDD%u] image='%s' unresolved (status=0x%lx)\n",
                          (UINT64)i, t->fdd[i].image, (UINT64)s);
            g_miss_fdd[i] = TRUE;
            continue;
        }

        image_disk_t *im = image_disk_create(vol, path, 512);
        if (!im) {
            serial_printf("  [FDD%u] image_disk_create failed\n", (UINT64)i);
            continue;
        }

        UINT64 fsz = im->base.total_sectors * 512;
        UINT8  boot[512];
        drive_param_t newp;
        for (UINTN x = 0; x < sizeof(newp); x++) ((UINT8 *)&newp)[x] = 0;
        newp.bios_id = d->param.bios_id;
        newp.valid   = TRUE;
        if (!image_floppy_geometry(fsz, image_boot_sector(im, boot), &newp)) {
            serial_printf("  [FDD%u] image size %u B not a standard floppy\n",
                          (UINT64)i, (UINT64)fsz);
            image_disk_destroy(im);
            continue;
        }

        /* Replace any auto-mounted host binding. */
        if (d->image_drive) image_disk_destroy(d->image_drive);
        d->image_drive = im;
        d->host        = NULL;
        d->param       = newp;
    }

    /* CD slots */
    for (UINTN i = 0; i < TOPO_MAX_CD; i++) {
        if (t->cd[i].image[0] == 0) continue;
        emu_disk_t *d = disk_find_slot(EMU_DISK_CD, (UINT8)i);
        if (!d) continue;

        char buf[TOPO_PATH_MAX];
        UINTN k = 0;
        while (t->cd[i].image[k] && k + 1 < sizeof(buf)) {
            buf[k] = t->cd[i].image[k]; k++;
        }
        buf[k] = 0;

        fs_volume_t *vol = NULL;
        const char  *path = NULL;
        EFI_STATUS s = fs_volume_open_by_ref(buf, &vol, &path, FALSE); /* CD — read-only */
        if (EFI_ERROR(s)) {
            serial_printf("  [CD%u] image='%s' unresolved (status=0x%lx)\n",
                          (UINT64)i, t->cd[i].image, (UINT64)s);
            g_miss_cd[i] = TRUE;
            continue;
        }

        cd_backend_t *be = cd_backend_create_for_file(vol, path);
        if (!be) {
            serial_printf("  [CD%u] cd_backend_create_image failed\n",
                          (UINT64)i);
            continue;
        }

        cd_backend_t *old = d->cd_backend;
        cdda_detach_backend(old);   /* atomic stop+clear, waits for in-flight render (UAF-safe) */
        d->cd_backend = be;
        if (old) cd_backend_destroy(old);
        d->host = NULL;
    }
}

/* ================================================================== */
/* Public init                                                         */
/* ================================================================== */

void disk_detect_all(void)
{
    emu_disk_count = 0;

    const topology_t *t = topology_get();
    if (!t) {
        serial_print("\n--- Guest Disk Setup: topology not ready ---\n\n");
        return;
    }

    serial_print("\n--- Guest Disk Setup ---\n\n");

    build_slots_from_topology(t);
    bind_hdd_persistent(t);
    /* USB MSC class probe (xhci_post_init_attach) ran earlier in
     * host_disk_detect_all so USB-MSC boot disks appear in host_disk[]
     * for the identity scan.  Here we only do emu_disk-side routing:
     * classify host disks, run automount_usb (which walks host_disk[]),
     * and mount topology-declared images. */
    classify_all_host_disks();
    automount_usb();
    mount_topology_images(t);
    bind_host_optical();

    if (emu_disk_count == 0)
        serial_print("  No slots declared — topology empty\n");

    serial_print("\n");

    /* Run the backend contract battery against the synthetic RAM
     * backend plus the live emu_disks[] backends (read-only).  Compiled
     * out in DEBUG_MODE == 0. */
    disk_backend_selftest();
    cd_backend_selftest();
}

/* ================================================================== */
/* Summary                                                             */
/* ================================================================== */

void disk_print_summary(void)
{
    serial_print("--- Disk Summary ---\n\n");

    if (emu_disk_count == 0) {
        serial_print("  No disks\n\n");
        return;
    }

    for (UINTN i = 0; i < emu_disk_count; i++) {
        emu_disk_t *d = &emu_disks[i];
        if (!d->param.valid) continue;

        serial_print("  ");
        serial_print_hex(d->param.bios_id);
        serial_print(": ");

        if (d->host && d->host->is_guest_image)
                                   serial_print("[IMG]  ");
        else if (d->cd_backend &&
                 !d->cd_backend->is_media_present(d->cd_backend))
                                   serial_print("[EMPTY]");
        else if (d->host) {
            switch (d->host->type) {
            case HOST_DISK_USB:  serial_print("[USB]  "); break;
            case HOST_DISK_NVME: serial_print("[NVMe] "); break;
            case HOST_DISK_AHCI: serial_print("[AHCI] "); break;
            case HOST_DISK_ATA:  serial_print("[ATA]  "); break;
            case HOST_DISK_BLOCKDEV: serial_print("[BLK]  "); break;
            }
        } else if (d->cd_backend)  serial_print("[CD]   ");
        else                       serial_print("[----] ");

        serial_print_dec((INT64)((d->param.total_sectors * d->param.block_size)
                                 / (1024 * 1024)));
        serial_print(" MB\n");
    }

    serial_print("\n");
}

/* ================================================================== */
/* Public BIOS-facing API                                              */
/* ================================================================== */

UINT8 disk_bios_hdd_count(void)
{
    UINT8 n = 0;
    for (UINTN i = 0; i < emu_disk_count; i++) {
        emu_disk_t *d = &emu_disks[i];
        if (d->param.valid && d->kind == EMU_DISK_HDD &&
            d->host)
            n++;
    }
    return n;
}

UINT8 disk_bios_floppy_count(void)
{
    UINT8 n = 0;
    for (UINTN i = 0; i < emu_disk_count; i++)
        if (emu_disks[i].param.valid && emu_disks[i].kind == EMU_DISK_FDD)
            n++;
    return n;
}

UINT8 disk_bios_cd_count(void)
{
    UINT8 n = 0;
    for (UINTN i = 0; i < emu_disk_count; i++)
        if (emu_disks[i].param.valid && emu_disks[i].kind == EMU_DISK_CD)
            n++;
    return n;
}

emu_disk_t *disk_get_bios_drive(UINT8 bios_id)
{
    return disk_find(bios_id);
}

UINT16 disk_drive_cylinders(const emu_disk_t *d)       { return d->param.cylinders; }
UINT16 disk_drive_heads(const emu_disk_t *d)           { return d->param.heads; }
UINT16 disk_drive_spt(const emu_disk_t *d)             { return d->param.sectors_per_track; }
UINT64 disk_drive_total_sectors(const emu_disk_t *d)   { return d->param.total_sectors; }
UINT16 disk_drive_block_size(const emu_disk_t *d)      { return (UINT16)d->param.block_size; }
UINT8  disk_drive_bios_id(const emu_disk_t *d)         { return d->param.bios_id; }
BOOLEAN disk_drive_is_cdrom(const emu_disk_t *d)       { return d->kind == EMU_DISK_CD; }

/* ================================================================== */
/* Setup-UI helper: describe loaded media at a slot                    */
/* ================================================================== */

/* Trim trailing spaces on a NUL-terminated buffer. */
static void rtrim(char *s)
{
    UINT32 n = 0;
    while (s[n]) n++;
    while (n > 0 && s[n - 1] == ' ') s[--n] = 0;
}

static UINT32 str_copy_n(char *dst, UINT32 cap, const char *src)
{
    UINT32 n = 0;
    if (!dst || cap == 0) return 0;
    if (src) while (src[n] && n + 1 < cap) { dst[n] = src[n]; n++; }
    dst[n] = 0;
    return n;
}

/* 공통 — emu_disk 한 개에 대한 라벨 빌드. */
static void describe_emu_disk(const emu_disk_t *d, char *out, UINT32 out_sz)
{
    if (!d) return;

    if (d->host && d->host->present) {
        str_copy_n(out, out_sz, d->host->model);
        rtrim(out);
        UINT32 n = 0;
        while (out[n]) n++;
        const char *suffix = " (auto)";
        for (UINT32 i = 0; suffix[i] && n + 1 < out_sz; i++) out[n++] = suffix[i];
        out[n] = 0;
        return;
    }

    if (d->kind == EMU_DISK_CD) {
        if (d->cd_backend && d->cd_backend->is_media_present(d->cd_backend)) {
            if (d->cd_backend->real) { snprintf(out, out_sz, "%s (auto)", d->cd_backend->label); return; }
            str_copy_n(out, out_sz, "image");
            return;
        }
        /* Empty CD slot — same wording as FDD/HDD for cross-slot
         * consistency.  Setup wraps in [...] so this renders as
         * "[(no media)]". */
        str_copy_n(out, out_sz, "(no media)");
        return;
    }

    if (d->kind == EMU_DISK_FDD) {
        if (d->image_drive)
            str_copy_n(out, out_sz, "image");
        else
            str_copy_n(out, out_sz, "(no media)");
        return;
    }

    /* HDD without host pointer — 미바인딩 */
    str_copy_n(out, out_sz, "(no media)");
}

/* IDE position → emu_disk 매핑.  topology singleton 의 hdd[]/cd[].ide
 * 와 cross-reference.  HDD/CD 두 종류 다 검사, 매칭 첫 슬롯 반환.
 */
static emu_disk_t *find_at_ide(UINT8 ide_pos)
{
    extern const topology_t *topology_get(void);   /* config/topology.h */
    const topology_t *t = topology_get();
    if (!t) return NULL;

    for (UINTN i = 0; i < emu_disk_count; i++) {
        emu_disk_t *d = &emu_disks[i];
        UINT8 ide = 0xFF;
        if (d->kind == EMU_DISK_HDD) {
            if (d->topo_index >= TOPO_MAX_HDD) continue;
            ide = (UINT8)t->hdd[d->topo_index].ide;
        } else if (d->kind == EMU_DISK_CD) {
            if (d->topo_index >= TOPO_MAX_CD) continue;
            ide = (UINT8)t->cd[d->topo_index].ide;
        } else continue;
        if (ide == ide_pos) return d;
    }
    return NULL;
}

void disk_describe_at_ide(UINT8 ide_pos, char *out, UINT32 out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = 0;
    emu_disk_t *d = find_at_ide(ide_pos);
    if (!d) return;            /* slot 없음 — 빈 출력 */
    describe_emu_disk(d, out, out_sz);
}

void disk_describe_at_fdd(UINT8 fdd_idx, char *out, UINT32 out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = 0;
    /* FDD bios_id = topo_idx (0x00 / 0x01). */
    emu_disk_t *d = disk_find(fdd_idx);
    if (!d || d->kind != EMU_DISK_FDD) {
        /* Slot not allocated in live emu_disks[] — most commonly the
         * user just toggled topology.fdd[i].type from NONE to a real
         * drive in Setup; the slot will exist after reboot.  The Media
         * row visibility uses pending_topology so this row appears now
         * regardless.  Render "(no media)" to match the post-reboot
         * empty-slot wording rather than producing a bare "[]". */
        str_copy_n(out, out_sz, "(no media)");
        return;
    }
    describe_emu_disk(d, out, out_sz);
}

/* Setup-UI specific: same as disk_describe_at_fdd, but additionally
 * filters out live media that the *pending* drive type would not accept.
 * Setup's editing model is "pending = post-reboot preview", so a 1.44 MB
 * USB stick mounted in a 3.5" HD slot should disappear from the Media
 * row the moment the user pivots that slot to 5.25" in pending — that
 * media will not survive the next reboot (drive_accepts_media will
 * reject it during automount), and showing it now would give the user
 * a misleading "1.44 MB media in a 5.25\" drive" composite.  Empty/no-
 * slot path matches disk_describe_at_fdd: "(no media)".
 *
 * Image-load (future): when topology.fdd[i].image gets a real loader,
 * the load handler must perform the symmetric check on its side and
 * refuse the load with a modal — Media row filtering only catches the
 * already-mounted live case. */
void disk_describe_pending_fdd_media(UINT8 fdd_idx,
                                     fdd_type_t pending_drive_type,
                                     char *out, UINT32 out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = 0;

    emu_disk_t *d = disk_find(fdd_idx);
    if (!d || d->kind != EMU_DISK_FDD) {
        str_copy_n(out, out_sz, "(no media)");
        return;
    }

    if (d->host && d->host->present &&
        !drive_accepts_media(pending_drive_type, d->host->floppy_cmos_type)) {
        /* Live media incompatible with pending drive — preview as empty.
         * Reboot will eject this media (automount won't re-bind it). */
        str_copy_n(out, out_sz, "(no media)");
        return;
    }

    describe_emu_disk(d, out, out_sz);
}

BOOLEAN disk_host_guest_bound(const host_disk_t *hd, UINT8 *kind, UINT8 *ide)
{
    const topology_t *t = topology_get();
    if (!hd) return FALSE;
    for (UINTN i = 0; i < emu_disk_count; i++) {
        const emu_disk_t *d = &emu_disks[i];
        if (d->host != hd) continue;
        if (kind) *kind = d->kind == EMU_DISK_HDD ? 'H' : d->kind == EMU_DISK_CD ? 'C' : 'F';
        if (ide) {
            *ide = 0xFF;
            if (t && d->kind == EMU_DISK_HDD && d->topo_index < TOPO_MAX_HDD) *ide = (UINT8)t->hdd[d->topo_index].ide;
            if (t && d->kind == EMU_DISK_CD  && d->topo_index < TOPO_MAX_CD)  *ide = (UINT8)t->cd[d->topo_index].ide;
        }
        return TRUE;
    }
    for (int p = 0; p < SETUP_USB_PORTS; p++)
        if (usb_disks[p].host == hd) {
            if (kind) *kind = 'H';
            if (ide)  *ide  = (UINT8)(TOPO_POS_USB_PORT1 + p);
            return TRUE;
        }
    return FALSE;
}

void disk_describe_passthrough_at_ide(UINT8 ide_pos, char *out, UINT32 out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = 0;
    emu_disk_t *d = find_at_ide(ide_pos);
    if (!d || !d->host || !d->host->present) return;

    str_copy_n(out, out_sz, d->host->model);
    rtrim(out);
    UINT32 n = 0;
    while (out[n]) n++;
    const char *suffix;
    switch (d->host->type) {
    case HOST_DISK_USB:  suffix = " (USB)";  break;
    case HOST_DISK_ATA:  suffix = " (ATA)";  break;
    case HOST_DISK_AHCI: suffix = " (AHCI)"; break;
    case HOST_DISK_NVME: suffix = " (NVMe)"; break;
    default:             suffix = "";        break;
    }
    for (UINT32 i = 0; suffix[i] && n + 1 < out_sz; i++) out[n++] = suffix[i];
    out[n] = 0;
}

/* ================================================================== */
/* Attach + reload                                                     */
/* ================================================================== */

void disk_attach_to_controllers(void)
{
    serial_print("\n--- Disk-to-controller mapping ---\n\n");

    const topology_t *topo = topology_get();
    if (!topo) {
        serial_print("  [WARN] topology not initialized — no attachments\n");
        return;
    }

    /* CMOS byte 0x10 — floppy drive types advertised by topology,
     * regardless of media presence.  FDD type=NONE slots publish
     * "no drive"; present slots publish their type even empty. */
    for (UINTN i = 0; i < TOPO_MAX_FDD; i++)
        cmos_set_floppy((UINT8)i, (UINT8)topo->fdd[i].type);

    /* Walk emu_disks in order.  For each one, look up its topology
     * slot and attach to the corresponding controller position. */
    for (UINTN i = 0; i < disk_count(); i++) {
        emu_disk_t *d = disk_get(i);
        if (!d || !d->param.valid) continue;

        switch (d->kind) {
        case EMU_DISK_FDD:
            /* The DRIVE's existence is published to the guest through CMOS
             * 0x10 above, independent of media.  What we hand the FDC is the
             * MEDIA: a NULL disk means "drive present, nothing inserted" —
             * the exact state disk_media_eject_floppy_live() produces.  A
             * declared-but-empty slot must come up in that state, or the FDC
             * reports media-present and every read fails down at the backend
             * with ST1=DE ("the disk is there but corrupt") instead of ST1=MA
             * ("there is no disk"), which guests read as a hard error rather
             * than an empty drive. */
            if (d->topo_index < TOPO_MAX_FDD)
                fdc_dev_attach(d->topo_index, slot_is_empty(d) ? NULL : d);
            break;

        case EMU_DISK_HDD: {
            if (!d->host)
                break;

            ide_position_t pos = topo->hdd[d->topo_index].ide;
            if (!pos_fitted(pos)) {
                serial_printf("  [disk] HDD.%d at position %d — the machine has no such position (Storage Controllers) · waits, unseen\n",
                              (INT64)d->topo_index, (INT64)pos);
                break;
            }
            if (TOPO_POS_IS_VIRTIO(pos)) {
                /* §virtio-blk — a virtio-blk PCI device (created at machine init for this position), not an ATA drive;
                 * no CMOS drive type — the firmware finds it on the PCI bus. */
                virtio_blk_bind(TOPO_POS_VIRTIO_INDEX(pos), d);
                break;
            }
            if (TOPO_POS_IS_VSCSI(pos)) {        /* §virtio-scsi — a target of the virtio-scsi controller */
                virtio_scsi_bind(TOPO_POS_VSCSI_INDEX(pos), d);
                break;
            }
            UINT8 ch  = (UINT8)(pos >> 1);
            UINT8 drv = (UINT8)(pos & 1);
            if (ata_dev_occupied(ch, drv)) {
                serial_printf("  [WARN] HDD.%d ide-position conflict "
                              "(ch=%d %s already taken)\n",
                              (INT64)d->topo_index, (INT64)ch,
                              drv == 0 ? "master" : "slave");
                break;
            }
            ata_dev_attach(ch, drv, d);

            if (d->topo_index < 2)
                cmos_set_hdd(d->topo_index,
                             disk_drive_cylinders(d),
                             (UINT8)disk_drive_heads(d),
                             (UINT8)disk_drive_spt(d));

            /* ...and the translation nibble SeaBIOS reads for this drive.
             * Keyed on the IDE position (= SeaBIOS cntl_id), not topo_index,
             * and not limited to the first two drives — see cmos.c §0x39. */
            cmos_set_hdd_translation((UINT8)pos,
                                     disk_drive_cylinders(d),
                                     (UINT8)disk_drive_heads(d),
                                     (UINT8)disk_drive_spt(d));
            break;
        }

        case EMU_DISK_CD: {
            ide_position_t pos = topo->cd[d->topo_index].ide;
            if (!pos_fitted(pos)) {
                serial_printf("  [disk] CD.%d at position %d — the machine has no such position (Storage Controllers) · waits, unseen\n",
                              (INT64)d->topo_index, (INT64)pos);
                break;
            }
            if (d->topo_index < TOPO_MAX_CD) g_cd_bound_pos[d->topo_index] = (UINT8)pos;
            if (TOPO_POS_IS_VSCSI(pos)) {        /* §virtio-scsi — a CD target of the virtio-scsi controller */
                virtio_scsi_bind(TOPO_POS_VSCSI_INDEX(pos), d);
                break;
            }
            if (pos > IDE_SECONDARY_SLAVE) {
                serial_printf("  [WARN] CD.%d: position %d takes no CD drive — not seen\n", (INT64)d->topo_index, (INT64)pos);
                break;
            }
            UINT8 ch  = (UINT8)(pos >> 1);
            UINT8 drv = (UINT8)(pos & 1);
            if (ata_dev_occupied(ch, drv)) {
                serial_printf("  [WARN] CD.%d ide-position conflict "
                              "(ch=%d %s already taken)\n",
                              (INT64)d->topo_index, (INT64)ch,
                              drv == 0 ? "master" : "slave");
                break;
            }
            ata_dev_attach(ch, drv, d);
            break;
        }

        default:
            break;
        }
    }

    /* Interlock: a disk now bound raw to the guest must not keep a host-side
     * mount alive (the guest writes its sectors) — drop any on-demand mounts. */
    for (UINTN i = 0; i < emu_disk_count; i++) {
        host_disk_t *h = emu_disks[i].host;
        if (h) {
            const char *p = host_disk_blockdev_path(h);
            if (p) pxh_disk_unmount_all(p);
        }
    }
}

/* ================================================================== */
/* §usb-live — the disk on a USB port, bound and let go while we run     */
/* ================================================================== */
/* All on the vCPU (guest/usb/usb_ports.c), with the port's device not attached. */

static const hdd_slot_t *usb_slot(int port, UINT8 *idx)
{
    const topology_t *t = topology_get();
    for (UINTN i = 0; t && i < TOPO_MAX_HDD; i++)
        if (t->hdd[i].present && t->hdd[i].ide == TOPO_POS_USB_PORT1 + port) { if (idx) *idx = (UINT8)i; return &t->hdd[i]; }
    return NULL;
}

emu_disk_t *disk_usb_get(int port) { return usb_disks[port].host ? &usb_disks[port] : NULL; }

/* The disk bound to the port is here and is the one the settings name. */
BOOLEAN disk_usb_current(int port)
{
    const hdd_slot_t *s = usb_slot(port, NULL);
    host_disk_t *hd = usb_disks[port].host;
    if (!s || !hd || !hd->present) return FALSE;
    if (s->id_type != HDD_IDENTITY_IMAGE) return !hd->is_guest_image && disk_slot_names(hd, s);
    char path[TOPO_PATH_MAX + 512];
    const char *hp = host_disk_blockdev_path(hd);
    return hd->is_guest_image && hp && disk_image_host_path(s->image, path, sizeof path, TRUE) && !strcmp(hp, path);
}

/* The guest's other slots already have this disk (it moves here at the next restart). */
static BOOLEAN usb_held_elsewhere(const hdd_slot_t *s)
{
    char path[TOPO_PATH_MAX + 512] = "";
    if (s->id_type == HDD_IDENTITY_IMAGE) (void)disk_image_host_path(s->image, path, sizeof path, TRUE);
    for (UINTN i = 0; i < host_disk_count(); i++) {
        host_disk_t *h = host_disk_get(i);
        if (!h || !h->present || !disk_host_guest_bound(h, NULL, NULL)) continue;
        const char *hp = h->is_guest_image ? host_disk_blockdev_path(h) : NULL;
        if (hp ? path[0] && !strcmp(hp, path) : disk_slot_names(h, s)) return TRUE;
    }
    return FALSE;
}

/* Bind what the settings put on the port.  FALSE = nothing to plug in: no disk named · not here now · held elsewhere —
 * `why` (may be empty) is for the user. */
BOOLEAN disk_usb_bind(int port, char *why, UINTN cap)
{
    why[0] = 0;
    UINT8 idx = 0;
    const hdd_slot_t *s = usb_slot(port, &idx);
    emu_disk_t *d = &usb_disks[port];
    if (!s || d->host || s->id_type == HDD_IDENTITY_NONE) return FALSE;
    if (usb_held_elsewhere(s)) {
        snprintf(why, cap, "USB Port %d: the guest still has this disk elsewhere - restart it", port + 1);
        return FALSE;
    }
    memset(d, 0, sizeof *d);
    d->kind             = EMU_DISK_HDD;
    d->topo_index       = idx;
    d->param.block_size = 512;
    d->param.bios_id    = bios_id_for(EMU_DISK_HDD, idx);
    if (s->id_type == HDD_IDENTITY_IMAGE) {
        char was[sizeof g_lock_refused];
        memcpy(was, g_lock_refused, sizeof was);
        g_lock_refused[0] = 0;
        bind_hdd_image(d, s);
        if (g_lock_refused[0]) snprintf(why, cap, "USB Port %d: %.60s is in use by another machine", port + 1, g_lock_refused);
        if (was[0]) memcpy(g_lock_refused, was, sizeof was);      /* the boot's message (vmm_main) shows the first one */
    } else if (s->id_type == HDD_IDENTITY_MBR) bind_hdd_mbr(d, s);
    else                                       bind_hdd_gpt_disk(d, s);
    if (!d->host) { memset(d, 0, sizeof *d); return FALSE; }
    d->param.valid = TRUE;
    const char *p = host_disk_blockdev_path(d->host);
    if (p) pxh_disk_unmount_all(p);
    return TRUE;
}

/* §usb-auto — no slot names it: the port is «Storage: (auto)» and usb_auto.c chose the disk. */
BOOLEAN disk_usb_bind_host(int port, host_disk_t *hd)
{
    emu_disk_t *d = &usb_disks[port];
    if (d->host || !hd || !hd->present || disk_host_guest_bound(hd, NULL, NULL)) return FALSE;
    memset(d, 0, sizeof *d);
    d->kind             = EMU_DISK_HDD;
    d->topo_index       = 0xFF;
    d->param.block_size = 512;
    d->param.bios_id    = (UINT8)(0xF0 + port);           /* in no boot order */
    if (passthrough_refused(d, hd)) { memset(d, 0, sizeof *d); return FALSE; }
    d->host                = hd;
    d->param.total_sectors = hd->total_sectors;
    if (!host_bpb_geometry(hd, &d->param)) synthesize_hdd_geometry(&d->param);
    d->param.valid = TRUE;
    const char *p = host_disk_blockdev_path(hd);
    if (p) pxh_disk_unmount_all(p);
    return TRUE;
}

void disk_usb_unbind(int port)
{
    emu_disk_t *d = &usb_disks[port];
    host_disk_t *hd = d->host;
    if (!hd) return;
    disk_io_drain();
    memset(d, 0, sizeof *d);
    if (!hd->is_guest_image) {                      /* still this computer's disk: its last writes go out now */
        if (!host_blockdev_flush_async(hd)) (void)host_disk_flush(hd);
        return;
    }
    char path[TOPO_PATH_MAX + 512];
    const char *hp = host_disk_blockdev_path(hd);
    snprintf(path, sizeof path, "%s", hp ? hp : "");
    host_disk_remove(hd);
    disk_pool_close_slot(DISK_POOL_USB(port));      /* after the last write: size · mtime are final */
    disk_image_unlock(path);
}

/* Re-run the entire topology-driven disk pipeline against the on-disk
 * /TOPOLOGY.INI as it stands right now.  Currently dormant — see the
 * declaration in disk.h.  Setup edits now apply across a full reset
 * (Save & Reset → host_reset_cold → VMM re-exec → fresh
 * topology_init / disk_detect_all from guest_machine_init).
 *
 * Order matters — see ata_dev_detach_all() / cd_backend_reset_all()
 * comments for why each step precedes the next.                       */
void disk_reload(void)
{
    serial_print("\n[disk_reload] re-reading TOPOLOGY.INI and rebuilding\n");

    /* 1. Drop controller→emu_disk pointers — disk_detect_all is about
     *    to compact the emu_disks[] array out from under them. */
    ata_dev_detach_all();
    fdc_dev_detach_all();

    /* 2. Drop every cd_backend / image_disk allocation.  The new topology
     *    may reference different disks or no CD/image drives at all;
     *    without a reset these static pools (and their owned
     *    fs_volume/fs_file handles) leak across the rebuild.  Guest image
     *    host_disk entries are kept and reused by path (bind_hdd_image). */
    cd_backend_reset_all();
    image_disk_reset_all();
    host_disk_backend_reset_all();

    /* 3. Re-read /TOPOLOGY.INI from primary metadata FAT.  Failure
     *    leaves the previous singleton intact (per topology_load
     *    contract) — we proceed with old topology and warn. */
    EFI_STATUS st = topology_init();
    if (EFI_ERROR(st))
        serial_printf("[disk_reload] topology_init failed (0x%lx) — "
                      "keeping previous topology\n", (UINT64)st);

    /* 4. Build the new emu_disks[] from the (possibly updated) topology
     *    and bind each slot to host media. */
    disk_detect_all();

    /* 5. Wire emu_disks back into ATA / FDC controllers + republish
     *    CMOS floppy/HDD bytes for SeaBIOS to read at next POST. */
    disk_attach_to_controllers();
}

/* ================================================================== */
/* Live media insert / eject                                            */
/*                                                                      */
/* These bind/unbind a single slot at a time without rebuilding the     */
/* whole topology — used by the Setup picker to swap floppy / CD media. */
/* On insert, the appropriate controller's attach API is re-called so   */
/* the disk-change line / UNIT ATTENTION fires (per A3 wiring).         */
/* ================================================================== */

#include "guest/disk/ata.h"
#include "guest/disk/fdc.h"

EFI_STATUS disk_media_insert_floppy_live(UINT8 slot, char *ref_text)
{
    if (slot >= TOPO_MAX_FDD || !ref_text) return EFI_INVALID_PARAMETER;
    emu_disk_t *d = disk_find_slot(EMU_DISK_FDD, slot);
    if (!d) return EFI_NOT_READY;

    /* Open + classify the new media first.  Failing here must not eject
     * what's already in the drive — only commit the eject step once we
     * know the new media is valid. */
    fs_volume_t *vol = NULL;
    const char  *path = NULL;
    EFI_STATUS s = fs_volume_open_by_ref(ref_text, &vol, &path, TRUE); /* writable floppy */
    if (EFI_ERROR(s)) return s;

    image_disk_t *im = image_disk_create(vol, path, 512);
    if (!im) return EFI_OUT_OF_RESOURCES;

    UINT64 fsz = im->base.total_sectors * 512;
    UINT8  boot[512];
    drive_param_t newp;
    for (UINTN k = 0; k < sizeof(newp); k++) ((UINT8 *)&newp)[k] = 0;
    newp.bios_id = d->param.bios_id;
    newp.valid   = TRUE;
    if (!image_floppy_geometry(fsz, image_boot_sector(im, boot), &newp)) {
        image_disk_destroy(im);
        return EFI_UNSUPPORTED;
    }

    /* Two-step swap when the slot already has media — guests see an
     * eject (dir_changed + disk absent on next probe) followed by an
     * insert (dir_changed again, fresh BPB).  This matches what real
     * floppy hardware exposes when a user pops one disk and inserts
     * another, and it lets older DOS drivers that explicitly look for
     * a media-absent state notice the change.  When the slot was
     * already empty the eject step is a no-op (no signal worth sending
     * on a clean insert). */
    BOOLEAN had_media = (d->host != NULL || d->image_drive != NULL);
    if (had_media) {
        /* §media-pull — the FDC lets go first (a transfer in flight on it will
         * fail as on a drive emptied mid-command), then the worker finishes
         * every request, and only then does the old image close. */
        fdc_dev_attach(slot, NULL);     /* eject step */
        disk_io_drain();
        if (d->image_drive) {
            image_disk_destroy(d->image_drive);
            d->image_drive = NULL;
        }
        d->host = NULL;
    }

    d->image_drive = im;
    d->param       = newp;
    fdc_dev_attach(slot, d);            /* insert step */
    hist_ev(HIST_STATE, HIST_ST_FLOPPY, slot * 2u + 1u, 0, 0);
    return EFI_SUCCESS;
}

void disk_media_eject_floppy_live(UINT8 slot)
{
    if (slot >= TOPO_MAX_FDD) return;
    emu_disk_t *d = disk_find_slot(EMU_DISK_FDD, slot);
    if (!d) return;

    /* Detach: clear FDC slot pointer + raise dir_changed for next probe.
     * §media-pull — before the image closes, as in the insert path above. */
    fdc_dev_attach(slot, NULL);
    disk_io_drain();
    if (d->image_drive) {
        image_disk_destroy(d->image_drive);
        d->image_drive = NULL;
    }
    d->host = NULL;
    hist_ev(HIST_STATE, HIST_ST_FLOPPY, slot * 2u, 0, 0);
}

BOOLEAN disk_cd_live_at(UINT8 slot, UINT8 pos)
{
    return slot < TOPO_MAX_CD && disk_find_slot(EMU_DISK_CD, slot) && g_cd_bound_pos[slot] == pos;
}

EFI_STATUS disk_media_insert_cd_live(UINT8 slot, char *ref_text)
{
    if (slot >= TOPO_MAX_CD || !ref_text) return EFI_INVALID_PARAMETER;
    emu_disk_t *d = disk_find_slot(EMU_DISK_CD, slot);
    if (!d) return EFI_NOT_READY;

    /* Build the new backend before touching the slot — failure leaves
     * the existing media intact. */
    fs_volume_t *vol = NULL;
    const char  *path = NULL;
    EFI_STATUS s = fs_volume_open_by_ref(ref_text, &vol, &path, FALSE); /* CD — read-only */
    if (EFI_ERROR(s)) return s;

    cd_backend_t *be = cd_backend_create_for_file(vol, path);
    if (!be) return EFI_OUT_OF_RESOURCES;

    /* One attach.  The "tray open -> tray close" the guest must see is not
     * something two back-to-back attaches can show — the guest is not running
     * between them, and the drive has one sense state, so the second simply
     * overwrote the first.  ata_dev_attach arms §cd-transition instead, which
     * holds the new disc behind an empty drive until the guest has seen it. */
    cd_backend_t *old = d->cd_backend;
    /* Stop any cdda playback against the outgoing backend before its
     * pointer goes away — otherwise the next mixer tick would deref a
     * destroyed file handle. */
    cdda_detach_backend(old);   /* atomic stop+clear, waits for in-flight render (UAF-safe) */

    const topology_t *t = topology_get();
    UINT8 channel = 0, drive = 0, ide_pos = 0;
    if (t) {
        ide_pos = (UINT8)t->cd[slot].ide;
        channel = ide_pos / 2;
        drive   = ide_pos % 2;
        if (TOPO_POS_IS_VSCSI(ide_pos)) t = NULL;   /* §virtio-scsi — not an ATA drive (its unit attention below) */
    }

    /* §media-pull — no read may outlive the old disc: ATA drops what it staged
     * from it and fails a read in flight, the worker finishes, then it closes. */
    if (t) ata_cd_media_pulled(channel, drive);
    disk_io_drain();
    d->cd_backend = be;
    if (old) cd_backend_destroy(old);
    d->host = NULL;
    if (t) ata_dev_attach(channel, drive, d);
    if (TOPO_POS_IS_VSCSI(ide_pos)) virtio_scsi_media_changed(TOPO_POS_VSCSI_INDEX(ide_pos));
    hist_ev(HIST_STATE, HIST_ST_CD, slot * 2u + 1u, 0, 0);
    return EFI_SUCCESS;
}

void disk_media_retry_missing(void)
{
    const topology_t *t = topology_get();
    for (int cd = 0; t && cd < 2; cd++)
        for (UINTN i = 0; i < (cd ? TOPO_MAX_CD : TOPO_MAX_FDD); i++) {
            BOOLEAN *miss = cd ? &g_miss_cd[i] : &g_miss_fdd[i];
            if (!*miss) continue;
            const char *image = cd ? t->cd[i].image : t->fdd[i].image;
            const emu_disk_t *d = disk_find_slot(cd ? EMU_DISK_CD : EMU_DISK_FDD, (UINT8)i);
            if (!image[0] || !d || !slot_is_empty(d)) { *miss = FALSE; continue; }   /* ejected, or something else is in */
            char ref[TOPO_PATH_MAX], msg[96];
            snprintf(ref, sizeof ref, "%s", image);
            if (EFI_ERROR(cd ? disk_media_insert_cd_live((UINT8)i, ref) : disk_media_insert_floppy_live((UINT8)i, ref))) continue;
            *miss = FALSE;
            const char *base = strrchr(image, '/');
            snprintf(msg, sizeof msg, "%s: %.60s inserted", cd ? "CD" : "Floppy", base ? base + 1 : image);
            serial_printf("[disk] %a (its disk came after the start)\n", msg);
            ui_toast_show(msg);
        }
}

void disk_media_eject_cd_live(UINT8 slot)
{
    if (slot >= TOPO_MAX_CD) return;
    emu_disk_t *d = disk_find_slot(EMU_DISK_CD, slot);
    if (!d) return;

    /* Replace with empty-tray backend so ATAPI keeps responding to
     * IDENTIFY PACKET but NOT_READY/MEDIUM_NOT_PRESENT for I/O.  Stop
     * cdda first if it was reading from this backend. */
    cd_backend_t *old = d->cd_backend;
    cdda_detach_backend(old);   /* atomic stop+clear, waits for in-flight render (UAF-safe) */

    const topology_t *t = topology_get();
    UINT8 channel = 0, drive = 0, ide_pos = 0;
    if (t) {
        ide_pos = (UINT8)t->cd[slot].ide;
        channel = ide_pos / 2;
        drive   = ide_pos % 2;
        if (TOPO_POS_IS_VSCSI(ide_pos)) t = NULL;   /* §virtio-scsi */
        else ata_cd_media_pulled(channel, drive);   /* §media-pull — as in the insert path */
    }
    disk_io_drain();
    d->cd_backend = cd_backend_create_empty();
    if (old) cd_backend_destroy(old);
    d->host = NULL;
    hist_ev(HIST_STATE, HIST_ST_CD, slot * 2u, 0, 0);
    if (t) ata_dev_attach(channel, drive, d);
    if (TOPO_POS_IS_VSCSI(ide_pos)) virtio_scsi_media_changed(TOPO_POS_VSCSI_INDEX(ide_pos));
}
