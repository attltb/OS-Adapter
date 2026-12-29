#define _GNU_SOURCE   /* PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP */
#include "tools/host_disk.h"
#include "driver/disk/gpt.h"
#include "tools/metadata.h"
#include "tools/serial.h"
#include "lock.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================== */
/* Global state                                                       */
/* ================================================================== */

static host_disk_t disks[HOST_DISK_MAX];
/* One host-disk request at a time (§disk-async, below) — also what a removal waits for. */
static pthread_mutex_t hd_io_mtx = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

/* Bare-metal host-disk-identification forensics (shown on-screen by vc.c).
 * Host disk is marked ONLY by matching the boot disk's GPT disk-GUID (scan_disk_
 * identity).  These expose WHY no host was identified: boot_guid NULL (boot disk
 * GUID never captured) vs present-but-mismatched (compare heads per disk). */
UINT64 g_dbg_boot_guid_null = 1;                 /* 1 = boot_disk_guid was NULL */
UINT64 g_dbg_boot_guid_head = 0;                 /* first 6 bytes of boot_disk_guid */
UINT64 g_dbg_disk_guid_head[HOST_DISK_MAX] = {0};/* first 6 bytes of each disk's GPT disk-GUID */
static UINTN       disk_cnt;

/* Baked boot-disk identity (DESIGN: unique-ID, not a content/layout guess).  The
 * GPT disk-GUID of the disk we were installed on is baked into the kernel cmdline
 * at make-usb/mkimage time (os_adapter_boot_guid=) and pushed here before the block
 * devices are scanned, so scan_disk_identity marks the EXACT matching disk as
 * the host/boot disk — regardless of /dev enumeration order or how many disks
 * carry an OS Adapter layout.  Unset (NULL) → the disk carrying our META
 * partition (single-install only). */
static UINT8       g_boot_guid[16];
static BOOLEAN     g_have_boot_guid;

void host_disk_set_boot_guid(const UINT8 *guid16)
{
    if (!guid16) { g_have_boot_guid = FALSE; return; }
    for (int i = 0; i < 16; i++) g_boot_guid[i] = guid16[i];
    g_have_boot_guid = TRUE;
}

host_disk_t *host_disk_get(UINTN index)
{
    if (index >= disk_cnt)
        return NULL;
    return &disks[index];
}

UINTN host_disk_count(void) { return disk_cnt; }

/* ================================================================== */
/* Add a disk to the list                                              */
/* ================================================================== */

/* §usb-live — disks also come and go while the guest runs (host/disk_hotplug.c's thread · the vCPU binding an image).
 * A disk is therefore opened and identified in a staging entry under reg_mtx, and put in the table only when it is
 * complete: nobody can take a half-identified entry for a disk that is not ours.  A removed entry stays where it is with
 * present = FALSE (other code holds pointers and indexes); it is taken again only when the table has no fresh entry
 * left, the longest-gone first, and never while a guest slot still points at it. */
static pthread_mutex_t reg_mtx = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static host_disk_t     stage;
static UINT32          gone_seq[HOST_DISK_MAX], gone_next;
BOOLEAN disk_host_guest_bound(const host_disk_t *hd, UINT8 *kind, UINT8 *ide);   /* guest/disk/disk.c */
static void hd_cache_drop(const host_disk_t *d);

/* §msc-async — one lock per table entry: held over a transfer made outside hd_io_mtx, so that the descriptor is not closed
 * (and its number given to another file) under it.  Order: reg_mtx → own → hd_io_mtx. */
static pthread_mutex_t own_mtx[HOST_DISK_MAX] = { [0 ... HOST_DISK_MAX - 1] = PTHREAD_MUTEX_INITIALIZER };
static pthread_mutex_t *own_of(const host_disk_t *d) { return d >= disks && d < disks + HOST_DISK_MAX ? &own_mtx[d - disks] : NULL; }

static host_disk_t *stage_begin(void)
{
    hd_cache_drop(&stage);
    memset(&stage, 0, sizeof stage);
    return &stage;
}

/* The staged disk → the table.  NULL = no room (the stage is closed). */
static host_disk_t *stage_publish(void)
{
    host_disk_t *d = NULL;
    BOOLEAN fresh = disk_cnt < HOST_DISK_MAX;
    if (fresh) d = &disks[disk_cnt];
    else {
        UINTN best = HOST_DISK_MAX;
        for (UINTN i = 0; i < HOST_DISK_MAX; i++)
            if (!disks[i].present && !disk_host_guest_bound(&disks[i], NULL, NULL) &&
                (best == HOST_DISK_MAX || gone_seq[i] < gone_seq[best])) best = i;
        if (best < HOST_DISK_MAX) d = &disks[best];
    }
    hd_cache_drop(&stage);
    if (!d) {
        serial_print("[host-disk] no room for one more disk\n");
        host_blockdev_close(&stage);
        return NULL;
    }
    hd_cache_drop(d);
    void *old = d->backend;                          /* a gone disk's (closed) backend — d is not in use */
    stage.present = FALSE;
    *d = stage;
    __atomic_store_n(&d->present, TRUE, __ATOMIC_RELEASE);
    if (fresh) __atomic_store_n(&disk_cnt, disk_cnt + 1, __ATOMIC_RELEASE);
    else free(old);
    memset(&stage, 0, sizeof stage);
    return d;
}

/* The disk is gone (unplugged · an image let go): no request reaches it any more, its descriptor is closed.  The entry
 * and its path stay readable until the entry is taken again. */
void host_disk_remove(host_disk_t *d)
{
    if (!d || !d->present) return;
    pthread_mutex_lock(&reg_mtx);
    pthread_mutex_t *own = own_of(d);
    if (own) pthread_mutex_lock(own);
    pthread_mutex_lock(&hd_io_mtx);
    __atomic_store_n(&d->present, FALSE, __ATOMIC_RELEASE);
    hd_cache_drop(d);
    host_blockdev_close(d);
    pthread_mutex_unlock(&hd_io_mtx);
    if (own) pthread_mutex_unlock(own);
    if (d >= disks && d < disks + HOST_DISK_MAX) gone_seq[d - disks] = ++gone_next;
    pthread_mutex_unlock(&reg_mtx);
}



/* ================================================================== */
/* Sector I/O                                                          */
/* ================================================================== */

/* Byte-level memcpy.  No libc here.  Hot path so keep simple word-aligned
 * loop where possible.  Used by the readahead cache below. */
static void hd_memcpy(void *dst, const void *src, UINTN n)
{
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    while (n--) *d++ = *s++;
}

/* ================================================================== */
/* Readahead cache                                                     */
/*                                                                     */
/* Guest workloads (FreeDOS CHKDSK, file ops) commonly issue many       *
 * single-sector INT 13h reads at sequential LBAs.  Each one bubbles    *
 * up to host_disk_read with count=1 — pricey when there are 5 layers   *
 * below (our guest IDE emul → host_disk_backend → host driver IDE      *
 * PIO → QEMU IDE emul → host file).  This cache prefetches a 64-      *
 * sector window on miss; subsequent sequential count=1 reads serve    *
 * from RAM with no backend round-trip.                                 *
 *                                                                      *
 * One-line cache is enough for the common workload (sequential).  An   *
 * LRU multi-line scheme is overkill — sequential access is the by-far  *
 * dominant pattern in DOS-era I/O.                                     */
/* ================================================================== */

/* Empirically 16 sectors is the sweet spot for FreeDOS workloads —      *
 * 64 wastes ~75% of prefetched data (CHKDSK average burst is ~12        *
 * sectors before jumping to a different LBA), making the L1 driver's   *
 * per-sector cost dominate.  16 matches the burst length while keeping  *
 * miss count low. */
#define HD_CACHE_SECTS 16
static UINT8           hd_cache_buf[HD_CACHE_SECTS * 512] __attribute__((aligned(512)));
static host_disk_t    *hd_cache_disk = NULL;
static UINT64          hd_cache_lba  = 0;
static UINTN           hd_cache_n    = 0;    /* 0 = empty / invalid */
/* Cache-coherence helpers for the unlocked fill window (see the comment
 * above host_disk_read):
 *   gen     — bumped by every invalidate; a prefetch fill publishes its
 *             result only if gen is unchanged, so a write that landed
 *             inside one of the fill's unlocked windows wins.
 *   filling — a prefetch fill owns hd_cache_buf while the cache is
 *             invalid; concurrent small reads take the direct path
 *             instead of starting a second fill into the same buffer. */
static UINT32          hd_cache_gen = 0;
static BOOLEAN         hd_cache_filling = FALSE;
/* 진행 중인 prefetch fill 이 «어느 창» 을 읽고 있는지.  쓰기가 겹치는지 판정하려면
 * 이게 필요하다 — fill 중에는 hd_cache_lba/n 이 아직 publish 되지 않았다. */
static host_disk_t    *hd_fill_disk = NULL;
static UINT64          hd_fill_lba  = 0;
static UINTN           hd_fill_n    = 0;

static void hd_cache_invalidate(void)
{
    hd_cache_n = 0;
    hd_cache_gen++;
}

static void hd_cache_drop(const host_disk_t *d)
{
    pthread_mutex_lock(&hd_io_mtx);
    if (hd_cache_disk == d || hd_fill_disk == d) hd_cache_invalidate();
    pthread_mutex_unlock(&hd_io_mtx);
}

/* Raw read — bypasses cache.  Same logic as the original host_disk_read. */
static EFI_STATUS host_disk_read_raw(host_disk_t *disk, UINT64 lba,
                                      UINTN count, void *buffer)
{
    if (disk->type == HOST_DISK_BLOCKDEV)
        return host_blockdev_read(disk, lba, count, buffer);
    return EFI_NOT_READY;
}

/* Cached read.  Hot path for guest single-sector workloads (CHKDSK +    *
 * generic FreeDOS file ops): hit ratio ≈ 91% on CHKDSK pattern,         *
 * collapsing many count=1 calls into one HD_CACHE_SECTS prefetch.       */
/* Raw write — backend dispatch, symmetric to host_disk_read_raw. */
static EFI_STATUS host_disk_write_raw(host_disk_t *disk, UINT64 lba,
                                      UINTN count, const void *buffer)
{
    if (disk->type == HOST_DISK_BLOCKDEV)
        return host_blockdev_write(disk, lba, count, buffer);
    return EFI_NOT_READY;
}

/* host_blockdev_read/write live in src/host/disk_blockdev.c (pread/pwrite on
 * the kernel block device); always linked alongside this file. */

/* One request = one backend transfer (fd_xfer loops over a short one).  It used to be cut into 4 KB pieces so that the
 * bare-metal global lock (IF masked) was held briefly; that lock is off (dev_lock.c), and the pieces only made the
 * write-behind worker slow enough that the vCPU waited for a free slot (BENCH-COMPARISON «XP 복사» · 12-16). */
static EFI_STATUS host_disk_rw(host_disk_t *disk, UINT64 lba, UINTN count, void *buffer, BOOLEAN is_write)
{
    return is_write ? host_disk_write_raw(disk, lba, count, buffer)
                    : host_disk_read_raw(disk, lba, count, buffer);
}

/* The readahead cache (hd_cache_*) is process-global mutable state with no
 * isolation.  All cache inspection/mutation happens under the global lock
 * (masks same-CPU ISR reentrancy, spins out other CPUs); the PHYSICAL I/O
 * happens outside it in one transfer (above).  A prefetch fill owns
 * hd_cache_buf via `filling` while the cache is invalid, and publishes its
 * window only if no invalidate (write) landed during the unlocked fill
 * (`gen` check) — a concurrent read-vs-write then returns either-or data,
 * which is ordinary concurrent-disk semantics. */
/* ★§disk-async — 호출자가 여럿이다: 디스크 I/O 작업자 · vCPU 의 동기 경로 · (예전엔) 오디오 스레드의 CDDA.
 *   위의 lock_acquire 는 베어메탈 시절의 IF 가림이고 지금 꺼져 있다(dev_lock.c) — 읽기 캐시(hd_cache_*)를
 *   지키는 것이 없었다.  읽기·쓰기·플러시 «한 번» 을 통째로 이 뮤텍스 아래 둔다. */
static EFI_STATUS host_disk_read_(host_disk_t *disk, UINT64 lba, UINTN count, void *buffer);
static EFI_STATUS host_disk_write_(host_disk_t *disk, UINT64 lba, UINTN count, const void *buffer);
EFI_STATUS host_disk_read(host_disk_t *disk, UINT64 lba, UINTN count, void *buffer)
{
    pthread_mutex_lock(&hd_io_mtx);
    EFI_STATUS s = host_disk_read_(disk, lba, count, buffer);
    pthread_mutex_unlock(&hd_io_mtx);
    return s;
}
EFI_STATUS host_disk_write(host_disk_t *disk, UINT64 lba, UINTN count, const void *buffer)
{
    pthread_mutex_lock(&hd_io_mtx);
    EFI_STATUS s = host_disk_write_(disk, lba, count, buffer);
    pthread_mutex_unlock(&hd_io_mtx);
    return s;
}

static EFI_STATUS host_disk_read_(host_disk_t *disk, UINT64 lba,
                                  UINTN count, void *buffer)
{
    if (!disk || !disk->present)
        return EFI_INVALID_PARAMETER;
    if (count == 0)
        return EFI_SUCCESS;

    lock_t lk;
    lock_acquire(&lk);

    /* Cache hit: requested range fully within cached window */
    if (hd_cache_disk == disk && hd_cache_n > 0 &&
        lba >= hd_cache_lba &&
        (lba + count) <= (hd_cache_lba + hd_cache_n)) {
        UINTN off = (UINTN)(lba - hd_cache_lba) * 512;
        hd_memcpy(buffer, hd_cache_buf + off, count * 512);
        lock_release(&lk);
        return EFI_SUCCESS;
    }

    /* Miss.  Large requests bypass the cache; small ones prefetch a full
     * line — unless another fill is in flight (it owns hd_cache_buf). */
    BOOLEAN prefetch = (count < HD_CACHE_SECTS) && !hd_cache_filling;
    UINT32  gen = 0;
    UINTN   want = 0;

    hd_cache_invalidate();
    if (prefetch) {
        hd_cache_filling = TRUE;
        gen = hd_cache_gen;
        want = HD_CACHE_SECTS;
        if (lba + want > disk->total_sectors)
            want = (UINTN)(disk->total_sectors - lba);
        if (want < count)
            want = count;   /* corner: tiny disk smaller than cache window */
        hd_fill_disk = disk; hd_fill_lba = lba; hd_fill_n = want;
    }
    lock_release(&lk);

    if (!prefetch)
        return host_disk_rw(disk, lba, count, buffer, FALSE);

    EFI_STATUS s = host_disk_rw(disk, lba, want, hd_cache_buf, FALSE);

    lock_acquire(&lk);
    hd_cache_filling = FALSE;
    hd_fill_disk = NULL; hd_fill_n = 0;
    if (!EFI_ERROR(s)) {
        if (hd_cache_gen == gen) {       /* no write landed mid-fill */
            hd_cache_disk = disk;
            hd_cache_lba  = lba;
            hd_cache_n    = want;
        }
        hd_memcpy(buffer, hd_cache_buf, count * 512);
    }
    lock_release(&lk);
    return s;
}

static EFI_STATUS host_disk_write_(host_disk_t *disk, UINT64 lba,
                                   UINTN count, const void *buffer)
{
    if (!disk || !disk->present)
        return EFI_INVALID_PARAMETER;

    /* ★readahead 캐시는 **겹칠 때만** 버린다.
     *
     * 예전 정책은 「쓰기가 오면 무조건 무효화」였고 근거가 "Writes are infrequent in
     * our workloads relative to reads" 였다.  그 전제는 **포맷·설치에서 정확히
     * 깨진다** — 쓰기와 읽기가 번갈아 오면 캐시가 사실상 없는 것과 같아진다
     * (사용자 관측: 포맷이 정본보다 느리다, 2026-08-25).
     *
     * 겹침 검사는 비교 두 번이고 **무효화가 필요한 경우엔 여전히 무효화**하므로
     * 정확성은 그대로다 — 조건이 좁아질 뿐이라 손해가 나올 자리가 없다.  다른
     * 디스크에 대한 쓰기가 이 디스크의 캐시를 버리던 것도 같이 없어진다.
     *
     * ★진행 중인 fill 도 봐야 한다: 그동안 hd_cache_lba/n 은 아직 publish 전이라
     *   0 이고, 그 창과 겹치는 쓰기를 놓치면 fill 이 낡은 바이트를 publish 한다.
     *   그래서 hd_fill_* 를 따로 들고 같이 검사한다(gen 이 올라가면 publish 가
     *   veto 되는 기존 경로는 그대로다). */
    lock_t lk;
    lock_acquire(&lk);
    BOOLEAN overlaps =
        (hd_cache_disk == disk && hd_cache_n > 0 &&
         lba < hd_cache_lba + hd_cache_n && hd_cache_lba < lba + count) ||
        (hd_cache_filling && hd_fill_disk == disk && hd_fill_n > 0 &&
         lba < hd_fill_lba + hd_fill_n && hd_fill_lba < lba + count);
    if (overlaps)
        hd_cache_invalidate();
    lock_release(&lk);

    return host_disk_rw(disk, lba, count, (void *)buffer, TRUE);
}

/* Durability barrier — dispatch to the backend's flush.  Non-blockdev
 * backends have no buffered layer of their own, so success is a no-op. */
EFI_STATUS host_disk_flush(host_disk_t *disk)
{
    if (!disk || !disk->present)
        return EFI_INVALID_PARAMETER;
    if (disk->type == HOST_DISK_BLOCKDEV) {
        pthread_mutex_lock(&hd_io_mtx);
        EFI_STATUS s = host_blockdev_flush(disk);
        pthread_mutex_unlock(&hd_io_mtx);
        return s;
    }
    return EFI_SUCCESS;
}

/* §msc-async (host_disk.h).  op: 0 read · 1 write · 2 flush */
static EFI_STATUS own_do(host_disk_t *d, int op, UINT64 lba, UINTN count, void *buf)
{
    pthread_mutex_t *own = d ? own_of(d) : NULL;
    if (!own) return EFI_INVALID_PARAMETER;
    pthread_mutex_lock(own);
    EFI_STATUS s = !d->present || d->type != HOST_DISK_BLOCKDEV ? EFI_NOT_READY
                 : op == 2 ? host_blockdev_flush(d) : host_disk_rw(d, lba, count, buf, op == 1);
    pthread_mutex_unlock(own);
    if (op == 1) hd_cache_drop(d);                   /* after it: a cache line read meanwhile may be the old data */
    return s;
}
EFI_STATUS host_disk_read_own(host_disk_t *d, UINT64 lba, UINTN n, void *buf)        { return own_do(d, 0, lba, n, buf); }
EFI_STATUS host_disk_write_own(host_disk_t *d, UINT64 lba, UINTN n, const void *buf) { return own_do(d, 1, lba, n, (void *)buf); }
EFI_STATUS host_disk_flush_own(host_disk_t *d)                                       { return own_do(d, 2, 0, 0, NULL); }

/* ================================================================== */
/* Disk identity scan (MBR signature · GPT disk-GUID · our META)       */
/* ================================================================== */

static UINT8 scan_buf[512] __attribute__((aligned(512)));

#define MAX_GPT_SCAN  32
static gpt_entry_t gpt_entries[MAX_GPT_SCAN];

static BOOLEAN gpt_entry_empty(const gpt_entry_t *e)
{
    for (int k = 0; k < 16; k++)
        if (e->type_guid[k] != 0) return FALSE;
    return TRUE;
}

/* Read GPT partition entries into gpt_entries[].
 * Returns the number of valid entries read, 0 on failure. */
static UINTN read_gpt_entries(host_disk_t *disk, gpt_header_t *hdr)
{
    UINT32 entry_size = hdr->partition_entry_size;
    if (entry_size < 128)
        return 0;

    UINT32 count = hdr->num_partition_entries;
    if (count > MAX_GPT_SCAN)
        count = MAX_GPT_SCAN;

    UINT32 per_sector = 512 / entry_size;
    if (per_sector == 0)
        return 0;

    UINT32 read = 0;
    UINT64 lba = hdr->partition_entry_lba;

    while (read < count) {
        if (EFI_ERROR(host_disk_read(disk, lba, 1, scan_buf)))
            break;

        for (UINT32 j = 0; j < per_sector && read < count; j++) {
            const gpt_entry_t *src =
                (const gpt_entry_t *)(scan_buf + j * entry_size);
            gpt_entries[read] = *src;
            read++;
        }
        lba++;
    }

    return read;
}

/* Read a disk's identity: MBR signature + first-FAT volser (MBR disks), GPT
 * disk-GUID (GPT disks), and whether it carries our META partition (= our boot
 * disk).  Sets mbr_disk_signature, mbr_volser, is_gpt, gpt_disk_guid, meta_lba,
 * and is_host_disk on a boot-GUID match. */
static void scan_disk_identity(host_disk_t *disk, const UINT8 *boot_guid)
{
    disk->meta_lba = 0;
    disk->mbr_disk_signature = 0;
    disk->mbr_volser = 0;

    /* Step 1: Read LBA 0 — check for protective MBR */
    if (EFI_ERROR(host_disk_read(disk, 0, 1, scan_buf)))
        return;
    if (scan_buf[510] != 0x55 || scan_buf[511] != 0xAA)
        return;

    /* MBR signature at offset 0x1B8 (4 bytes, little-endian).  For GPT
     * disks this is usually zero; for MBR-partitioned disks it's the
     * per-disk identifier that /TOPOLOGY.INI identity_mbr matches. */
    disk->mbr_disk_signature = (UINT32)scan_buf[0x1B8]
                             | ((UINT32)scan_buf[0x1B9] <<  8)
                             | ((UINT32)scan_buf[0x1BA] << 16)
                             | ((UINT32)scan_buf[0x1BB] << 24);

    /* §usb-live — a stick formatted as one volume, without a partition table: sector 0 is the volume's own boot sector,
     * and its serial is all there is to know the stick by (mkfs.fat leaves 0 where a signature would be). */
    if (scan_buf[0] == 0xEB || scan_buf[0] == 0xE9) {
        UINT32 off = !memcmp(scan_buf + 3, "EXFAT   ", 8) ? 0x64 : !memcmp(scan_buf + 3, "NTFS    ", 8) ? 0x48
                   : !memcmp(scan_buf + 0x52, "FAT32", 5) ? 0x43 : !memcmp(scan_buf + 0x36, "FAT", 3) ? 0x27 : 0;
        if (off) {
            memcpy(&disk->mbr_volser, scan_buf + off, 4);
            return;
        }
    }

    BOOLEAN has_gpt = FALSE;
    UINT32  first_fat_start_lba = 0;
    for (int i = 0; i < 4; i++) {
        UINT8 type = scan_buf[446 + i * 16 + 4];
        if (type == MBR_TYPE_GPT_PROTECTIVE) {
            has_gpt = TRUE;
            break;
        }
        /* First FAT partition (any of FAT12/16/32 variants) — capture
         * its start LBA so we can read its VBR for the volume serial.
         * 0x05/0x0F (extended) intentionally skipped — extended
         * partition's first sector is an EBR, not a FAT VBR. */
        if (first_fat_start_lba == 0 &&
            (type == 0x01 || type == 0x04 || type == 0x06 ||
             type == 0x0B || type == 0x0C || type == 0x0E)) {
            first_fat_start_lba = (UINT32)scan_buf[446 + i * 16 +  8]
                                | ((UINT32)scan_buf[446 + i * 16 +  9] <<  8)
                                | ((UINT32)scan_buf[446 + i * 16 + 10] << 16)
                                | ((UINT32)scan_buf[446 + i * 16 + 11] << 24);
        }
    }
    if (!has_gpt) {
        /* MBR-partitioned disk — record the first FAT partition's volser
         * if available.  scan_buf gets reused for the VBR read; the MBR
         * partition table data is already extracted above. */
        if (first_fat_start_lba != 0 &&
            !EFI_ERROR(host_disk_read(disk, first_fat_start_lba, 1, scan_buf))) {
            /* BPB_FATSz16 (offset 0x16, 2 bytes) == 0 → FAT32 (volser
             * at 0x43), otherwise FAT12/16 (volser at 0x27). */
            UINT16 fatsz16 = (UINT16)scan_buf[0x16]
                           | ((UINT16)scan_buf[0x17] << 8);
            UINT32 off = (fatsz16 == 0) ? 0x43 : 0x27;
            disk->mbr_volser = (UINT32)scan_buf[off]
                             | ((UINT32)scan_buf[off + 1] <<  8)
                             | ((UINT32)scan_buf[off + 2] << 16)
                             | ((UINT32)scan_buf[off + 3] << 24);
        }
        return;
    }

    disk->is_gpt = TRUE;

    /* Step 2: Read LBA 1 — GPT header */
    if (EFI_ERROR(host_disk_read(disk, 1, 1, scan_buf)))
        return;

    gpt_header_t *hdr = (gpt_header_t *)scan_buf;
    if (hdr->signature != GPT_SIGNATURE)
        return;

    /* GPT disk-GUID — the whole-disk identity used for foreign-GPT-disk
     * passthrough (HDD_IDENTITY_GPT_DISK). */
    for (int k = 0; k < 16; k++) disk->gpt_disk_guid[k] = hdr->disk_guid[k];

    /* Forensic: record this disk's GPT disk-GUID head for on-screen compare. */
    {
        UINTN di = disk == &stage ? disk_cnt : (UINTN)(disk - disks);   /* the entry it is about to take */
        if (di < HOST_DISK_MAX) {
            UINT64 h = 0;
            for (int k = 0; k < 6; k++) h = (h << 8) | hdr->disk_guid[k];
            g_dbg_disk_guid_head[di] = h;
        }
    }

    /* Check if this is the boot disk by comparing GPT disk GUID */
    if (boot_guid) {
        BOOLEAN match = TRUE;
        for (int k = 0; k < 16; k++) {
            if (hdr->disk_guid[k] != boot_guid[k]) {
                match = FALSE;
                break;
            }
        }
        if (match)
            disk->is_host_disk = TRUE;
    }

    /* Step 3: Read partition entries */
    gpt_header_t hdr_copy = *hdr;  /* save before scan_buf is reused */
    UINTN num = read_gpt_entries(disk, &hdr_copy);
    if (num == 0)
        return;

    /* Step 4: our META partition, by GPT partition NAME (its type GUID is the
     * generic Microsoft Basic Data — DESIGN-META-KERNEL-FS.md).  A disk carrying
     * it is our boot disk: ESP + META + Data, none of it the guest's. */
    for (UINTN i = 0; i < num; i++) {
        if (gpt_entry_empty(&gpt_entries[i]))
            continue;
        if (!gpt_entry_name_eq(&gpt_entries[i], OS_ADAPTER_META_GPT_NAME))
            continue;
        disk->meta_lba = gpt_entries[i].starting_lba;
        serial_printf("  [host-disk] OS Adapter boot disk %s: META at LBA %d\n",
                      disk->model, (INT64)disk->meta_lba);
        break;
    }
}

/* ================================================================== */
/* Linux/KVM kernel-block-device enumeration entry (DESIGN §5.1)        */
/* ================================================================== */

/* The kernel owns hardware enumeration, so on the Linux entry we register a
 * kernel block device by path instead of scanning our (REMOVE) ATA/AHCI/NVMe/
 * USB drivers (the host_disk_detect_all attach_* path above).  Adds a
 * HOST_DISK_BLOCKDEV entry, then reads its identity (scan_disk_identity reads
 * via host_disk_read, so it is backend-neutral).  boot_guid is the GPT GUID of
 * the disk we were installed on (kernel cmdline); without one, the disk that
 * carries our META partition is the host/boot disk.
 *
 * host_disk_attach_blockdev lives in host/disk_blockdev.c on Linux; the EFI
 * build links the weak stub below and never calls this. */
static host_disk_t *stage_blockdev(const char *path)
{
    host_disk_t *d = stage_begin();
    if (EFI_ERROR(host_disk_attach_blockdev(d, path)))
        return NULL;
    scan_disk_identity(d, g_have_boot_guid ? g_boot_guid : NULL);
    /* Boot/host-disk identity.  With a baked boot GUID, scan_disk_identity has
     * already set is_host_disk on the exact disk-GUID match.  Without one,
     * fall back to "the disk that carries our META partition" — correct for a
     * single install, ambiguous for two (which is exactly what the GUID
     * disambiguates, so don't apply the fallback when we have one).
     * Nor when the machine folder was handed to us (META_MOUNT — every install since
     * 2026-11-13): a META partition is then an old install's, on a disk like any other. */
    const char *mf = getenv("META_MOUNT");
    if (!g_have_boot_guid && d->meta_lba != 0 && !(mf && *mf))
        d->is_host_disk = TRUE;
    return d;
}

host_disk_t *host_disk_register_blockdev(const char *path)
{
    pthread_mutex_lock(&reg_mtx);
    host_disk_t *d = stage_blockdev(path) ? stage_publish() : NULL;
    pthread_mutex_unlock(&reg_mtx);
    if (!d) return NULL;
    serial_print("[host-disk] registered block device: ");
    serial_print(d->model);
    serial_print("\n");
    return d;
}

/* The same disk by what is written on it. */
static BOOLEAN same_identity(const host_disk_t *a, const host_disk_t *b)
{
    if (a->is_gpt != b->is_gpt) return FALSE;
    if (a->is_gpt) return memcmp(a->gpt_disk_guid, b->gpt_disk_guid, 16) == 0;
    return a->mbr_disk_signature == b->mbr_disk_signature && a->mbr_volser == b->mbr_volser &&
           a->total_sectors == b->total_sectors;
}

/* §usb-live — a disk plugged in while we run.  `fill` completes the entry (model · USB-ness · content class) before
 * anybody can see it.  The disk we run from, pulled out and put back, is still not the guest's. */
host_disk_t *host_disk_hot_add(const char *path, void (*fill)(host_disk_t *d, const char *path))
{
    pthread_mutex_lock(&reg_mtx);
    host_disk_t *d = stage_blockdev(path);
    if (d) {
        for (UINTN i = 0; i < disk_cnt; i++)
            if (disks[i].is_host_disk && same_identity(&disks[i], d)) d->is_host_disk = TRUE;
        if (fill) fill(d, path);
        d = stage_publish();
    }
    pthread_mutex_unlock(&reg_mtx);
    return d;
}

/* §win-pick — a disk of this computer listed for Setup's passthrough choice by its identity alone (Windows: the
 * layout / size / model queries need no read access — host/disk_enum.c).  Never attached to a guest from here:
 * a machine that uses it gets it through KVM_HOST_DISKS, opened properly (§win-box). */
EFI_STATUS host_blockdev_attach_info(host_disk_t *disk, const char *path, UINT64 bytes);
host_disk_t *host_disk_register_info(const char *path, UINT64 bytes, BOOLEAN gpt, UINT32 mbr_sig,
                                     const UINT8 *gpt_guid, const char *model, BOOLEAN usb, BOOLEAN host)
{
    pthread_mutex_lock(&reg_mtx);
    host_disk_t *d = stage_begin();
    if (EFI_ERROR(host_blockdev_attach_info(d, path, bytes))) { pthread_mutex_unlock(&reg_mtx); return NULL; }
    d->is_gpt = gpt;
    d->mbr_disk_signature = gpt ? 0 : mbr_sig;
    if (gpt && gpt_guid) for (int k = 0; k < 16; k++) d->gpt_disk_guid[k] = gpt_guid[k];
    for (int i = 0; model && i < (int)sizeof d->model - 1 && model[i]; i++) d->model[i] = model[i];
    d->is_usb = usb;
    d->is_host_disk = host;                       /* the disk Windows is on: never offered */
    d = stage_publish();
    pthread_mutex_unlock(&reg_mtx);
    if (!d) return NULL;
    serial_print("[host-disk] listed (identity only): ");
    serial_print(path);
    serial_print("\n");
    return d;
}

host_disk_t *host_disk_register_guest_image(const char *path)
{
    pthread_mutex_lock(&reg_mtx);
    host_disk_t *d = stage_begin();
    if (EFI_ERROR(host_disk_attach_blockdev(d, path))) {
        pthread_mutex_unlock(&reg_mtx);
        return NULL;
    }
    /* Identity is still read (mbr signature etc. — the Setup UI shows it), but
     * this is the guest's disk: never our boot disk, whatever it carries. */
    scan_disk_identity(d, NULL);
    d->is_host_disk   = FALSE;
    d->is_guest_image = TRUE;
    d = stage_publish();
    pthread_mutex_unlock(&reg_mtx);
    if (!d) return NULL;
    serial_print("[host-disk] guest image: ");
    serial_print(path);
    serial_print("\n");
    return d;
}

/* host_disk_attach_blockdev lives in src/host/disk_blockdev.c (open + size
 * probe of the kernel block device); always linked alongside this file. */

/* ================================================================== */
/* Print summary                                                       */
/* ================================================================== */

static const char *type_str(host_disk_type_t t)
{
    switch (t) {
    case HOST_DISK_ATA:  return "ATA ";
    case HOST_DISK_AHCI: return "AHCI";
    case HOST_DISK_NVME: return "NVMe";
    case HOST_DISK_USB:  return "USB ";
    case HOST_DISK_BLOCKDEV: return "BLK ";
    }
    return "??? ";
}

void host_disk_print_summary(void)
{
    serial_print("\n--- Host Disk Summary ---\n\n");

    if (disk_cnt == 0) {
        serial_print("  No disks detected\n");
        return;
    }

    for (UINTN i = 0; i < disk_cnt; i++) {
        host_disk_t *d = &disks[i];
        if (!d->present) continue;

        serial_printf("  [%s] %d MB",
                      type_str(d->type),
                      (INT64)((d->total_sectors * 512) / (1024 * 1024)));

        if (d->model[0]) {
            serial_print("  ");
            serial_print(d->model);
        }

        if (d->is_host_disk)
            serial_print("  *HOST*");

        if (d->is_guest_image)
            serial_print("  (guest image)");

        serial_print("\n");
    }

    serial_print("\n");
}
