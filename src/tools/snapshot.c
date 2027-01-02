/*
 * snapshot.c — In-app snapshot engine v2.
 *
 * Iterates a registry of snapshot_device_ops_t entries (filled by each
 * device at init) to serialize VM state to a single FAT file under
 * /SNAPSHOT/<name>.SNP in the machine folder (§snap-name).  See snapshot.h for
 * the registration model and tradeoffs vs QEMU's vmstate.
 *
 * On-disk layout:
 *
 *   +0     snapshot_header_v2_t                       (512 B)
 *   +512   guest hw state: [0..512) VMCB/VMX export,
 *          [512..1024) guest fxsave (FPU/MMX/SSE)     (1024 B)
 *   +1536  device TLV stream:
 *            { magic, version, fingerprint, size }    (16 B)
 *            payload[size]
 *            ...
 *            { 0, 0, 0, 0 }                           (16 B sentinel)
 *   +...   EPT/NPT shadow (HPA + perm per page)       (g_guest_num_pages × 9 B)
 *   +...   guest memory — page-granular zero-RLE stream of records:
 *            UINT32 zero_pages
 *            UINT32 data_pages
 *            UINT8[data_pages × 4096]
 *          repeated until (zero+data) page counts cover g_guest_ram_size.
 *          ★This is the guest's ADDRESS SPACE, not one host buffer — each
 *          page is read from whatever currently backs that GPA (see
 *          guest_page_src).  §mem-image-is-the-guest-view.
 *
 * Variable size — hard-cap is the metadata partition size.  Worst case
 * (every page nonzero) is 128 MB guest RAM + 8 MB VGA VRAM + 288 KB EPT
 * shadow + ε device state ≈ 137 MB.  At post-boot the guest RAM section
 * collapses to a few MB since most pages are still zero-fill.
 */

#include "tools/hist.h"
#include <stdio.h>            /* printf — 진단 덤프 */
#include <string.h>           /* memcpy */
#include "tools/snapshot.h"
#include "tools/macro.h"   /* §mac-snap */
#include "guest/kbd/i8042.h"   /* i8042_inject_kbd_byte / raise — resume fixup */
#include "driver/kbd_dev.h"    /* the saving host's pending key releases */
#include "guest/command.h"
#include "guest/mmio.h"        /* mmio_region_index — §legacy-window 게이트 */
     /* bsp_kick / bsp_is_vcpu_thread — deferral to the vCPU */
#include "guest/usb/usb_ports.h"
#include "guest/quiesce.h"   /* §quiesce — 워커 정숙 ack */
/* jit_run's external termination request — see jit/run.c (JIT_EXIT_REQUESTED). */
void jit_request_exit(int reason);
#define JIT_EXIT_REQUESTED_EXT  15
#include <stdlib.h>             /* getenv — 진단 노브 */
#include <unistd.h>              /* usleep — deferral wait */
void hyb_post_end(const char *why);   /* hyb_meter.c §post-jit */
void jit_flush_all(void);   /* jit/jit.c — invalidate every cached translation */
void tlb_flush_all(void);   /* jit/mmu.c — invalidate every cached linear->phys */
void dcache_flush(void);    /* jit/run.c  — invalidate every decoded instruction */
#include "tools/serial.h"
#include "tools/debug/config.h"    /* DEBUG_MODE — gates snapshot_mem_equal / memrt selftest */
#include <time.h>
#include "tools/metadata.h"
#include "tools/tsc.h"             /* tsc_pause_begin / tsc_pause_end */
#include "guest/cpuid/cpuid.h"     /* cpuid_compute — guest-visible CPU descriptor */
#include "vm.h"
#include "fs/meta.h"
#include "guest/cpu/x86/jit/jit_engine.h"          /* jit_snapshot_sync_in — live-window load refresh */
#include "guest/vga/vga_state.h"
#include "guest/vga/vga_card1.h"   /* §dual-head — c1_vbe_lfb_reeval */
#include "guest/vga/vga_device.h"  /* vga_vram_alloc_mb — header vga_vram_mb */
#include "guest/pci/pci_emu.h"     /* pci_inventory_hash */
#include "guest/disk/topology.h"           /* topology_hash */
#include "guest/disk/disk_pool.h"          /* §pool-gen — disk write generations */
#include "guest/cpu/x86/cpu_clock.h"   /* gtsc_khz — the guest time base in the CPU descriptor */

/* guest_mem_base / guest_pages / guest_pages_perm / g_guest_ram_*
 * provided by vm.h. */
extern vcpu_t *vcpu;

/* "Any load happened since boot" latch — set inside snapshot_load on
 * success, queried by vc.c to gate the vintage POST sysconfig paint. */
static BOOLEAN g_load_occurred;

BOOLEAN snapshot_load_occurred(void) { return g_load_occurred; }

/* ================================================================== */
/* On-disk layout                                                       */
/* ================================================================== */

#define SNAPSHOT_FILE_MAGIC   0x32504E53U  /* 'SNP2' little-endian */
#define SNAPSHOT_FILE_VERSION 5U  /* v5: hw_state grew 512→1024 B — appended
                                   * guest fxsave (FPU/MMX/SSE) region so guest
                                   * FPU is captured.  Old v4 files reject on
                                   * load (no compat loader — regenerate the
                                   * snapshot).
                                   * v4: extent-record EPT shadow (cross-boot
                                   * via page-source registry). */
#define SNAPSHOT_HW_SIZE      1024U
#define SNAPSHOT_HEADER_SIZE  512U

typedef struct __attribute__((packed)) {
    UINT32 magic;
    UINT32 version;
    UINT8  slot_id;
    UINT8  valid;
    UINT8  backend_id;
    UINT8  reserved0;
    UINT64 timestamp_tsc;
    UINT64 save_wall_seconds;

    UINT32 guest_ram_mb;
    UINT32 vga_vram_mb;
    UINT64 hw_state_offset;
    UINT64 hw_state_size;
    UINT64 memory_offset;
    UINT64 memory_size;
    UINT64 device_section_offset;
    UINT64 file_size;

    /* EPT/NPT mapping shadow — guest_pages[] (HPA per page, 8 B each)
     * followed by guest_pages_perm[] (RWX bits per page, 1 B each).
     * Engine-owned section, dumped after the device TLV stream.       */
    UINT64 ept_shadow_offset;
    UINT64 ept_shadow_size;

    /* GPRs (not in VMCB save area) */
    UINT64 rbx, rcx, rdx, rsi, rdi, rbp;
    UINT64 r8, r9, r10, r11, r12, r13, r14, r15;

    /* Pending event + virtual-IRQ — backend-neutral encoding (vm.h).
     * Replaces the old raw EVENTINJ/VINTR qwords so a save on one
     * backend can load on the other.  Total 16 B at the same offset
     * as the previous two qwords, and both encodings are read the same
     * way, so no version bump is needed. */
    UINT8  pending_event_valid;
    UINT8  pending_event_vector;
    UINT8  pending_event_kind;          /* vm_event_kind_t */
    UINT8  pending_event_ec_valid;
    UINT32 pending_event_error_code;
    UINT8  pending_vintr;
    UINT8  pending_vintr_vector;
    UINT8  reserved_evt[6];

    /* Compatibility guards */
    UINT32 pci_inventory_hash;
    UINT32 disk_topology_hash;
    UINT32 cpu_feature_hash;
    UINT32 reserved1;

    /* User-editable display metadata.  Reserved region was 268 B; we
     * carve label/mode/thumb out of it but keep the tail zero-init so
     * older snapshots (everything 0) load with empty/unknown values —
     * no version bump needed.  thumb_* 는 payload 끝 thumbnail section
     * 위치. */
    char    label[40];
    UINT32  mode_w;
    UINT32  mode_h;
    UINT32  reserved_build_hash;   /* 옛 build_hash 슬롯 — 항상 0.  필드를 빼면
                                    * 뒤따르는 오프셋이 전부 밀려 기존 스냅샷이
                                    * 못 읽히므로 자리만 남긴다. */
    UINT64  thumb_offset;       /* file offset, 0 = no thumb (구 빌드) */
    UINT32  thumb_size;         /* bytes; 280×120×3 = 100800 max */
    UINT32  thumb_w;
    UINT32  thumb_h;
    char    saved_time_str[24]; /* "YYYY-MM-DD HH:MM:SS" + NUL */
    /* save_anchor_addr — 저장 시점의 호스트 anchor 함수 절대 주소.
     * VMM 베이스가 매 부팅(re-exec)마다 다르므로 host fn pointer 의 정합성을
     * 빠르게 진단하는 용도.  load 시점의 같은 anchor 와 다르면 cross-boot
     * 로드라는 신호 — 직접 reject 안 하고 serial 경고만 (정합성 검사가
     * 아니라 진단 보조).  0 = 옛 빌드 (필드 미존재 → 검사 skip). */
    UINT64  save_anchor_addr;
    /* 디스플레이 모드 — peek 가 "Mode" UI 필드로 노출.  옛 빌드 (필드
     * zero-init) 은 mode_kind=0 (UNKNOWN) → UI 가 mode_w/h 만으로 fallback. */
    UINT8   mode_kind;        /* vga_mode_kind_t */
    UINT8   mode_bpp;
    /* CPU state outside the VMCB state-save blob — added 2026-06-09 for the
     * zero-tolerance full-state diff.  Carved from reserved[]; old snapshots
     * read these as 0 (int_shadow off, DR0-3 = 0) — acceptable defaults. */
    UINT8   int_shadow;       /* guest interruptibility shadow (STI / MOV-SS) */
    UINT8   reserved_cpu[3];
    UINT64  dr[4];            /* guest DR0-DR3 (DR6/DR7 are in the hw_state blob) */

    /* ---- Guest-visible CPU descriptor (2026-08-08, M4) ----------------
     * "What CPU did the guest think it was running on, and how fast did its
     * time base tick."  NOT a load gate — CPUID has never been one here, on
     * purpose (see validate_header's note).  This is the thing that makes a
     * configuration divergence VISIBLE instead of silent, which matters most
     * across axes: the two emulators derive their CPU from different places
     * (our fixed cpuid_table + host adaptations vs 86Box's cpu_s tables), and
     * only some of that comes from the shared .ini.
     *
     * ★tsc_khz is the field that actually bites.  A guest that calibrated a
     *   delay loop at one rate and resumes at another keeps the loop count it
     *   measured — the count survives in guest RAM, only the wall-clock
     *   duration changes.  timestamp_tsc rebasing gives time CONTINUITY, not
     *   frequency agreement.
     *
     * ★0 = "not stated" (old snapshot, or an axis that has not filled it).
     *   Safe as a sentinel here — unlike the inventory hashes, 0 is OUTSIDE
     *   the legal domain of every one of these fields (no CPU reports an empty
     *   vendor string, family 0, or a 0 kHz time base).  Carved from
     *   reserved[], so old files parse unchanged with no version bump.       */
    UINT32  cpu_vendor[3];    /* CPUID(0) EBX, EDX, ECX — "GenuineIntel"       */
    UINT32  cpu_signature;    /* CPUID(1) EAX — family / model / stepping      */
    UINT32  cpu_features_edx; /* CPUID(1) EDX — the bits guests branch on      */
    UINT32  cpu_features_ecx; /* CPUID(1) ECX                                  */
    UINT32  cpu_tsc_khz;      /* guest time-base rate                          */

    /* §pool-gen (2026-11-19) — each hard disk slot's write history position at save:
     * (disk_id, gen) from its image's .osaw (guest/disk/disk_pool.c).  A restore is
     * refused when another machine or another program wrote that disk after it.
     * disk_gen_magic 0 = older snapshot (no check).  Carved from reserved[]. */
    UINT32  disk_gen_magic;   /* SNAPSHOT_DISK_GEN_MAGIC */
    UINT32  disk_id[8];       /* TOPO_MAX_HDD — 0 = slot not a tracked image */
    UINT32  disk_gen[8];

    UINT8   reserved[30];     /* was 98; 68 B carved for the disk generations */
} snapshot_header_v2_t;
#define SNAPSHOT_DISK_GEN_MAGIC 0x5741534FU   /* "OSAW" */
_Static_assert(sizeof(snapshot_header_v2_t) == 512,
               "snapshot header must be 512 bytes");

typedef struct __attribute__((packed)) {
    UINT32 magic;
    UINT32 version;
    UINT32 fingerprint;
    UINT32 size;
} snapshot_tlv_hdr_t;
_Static_assert(sizeof(snapshot_tlv_hdr_t) == 16,
               "TLV header must be 16 bytes");

/* EPT shadow extent record — covers a contiguous run of guest pages
 * sharing kind / perm with strictly increasing offset.  Dumped after
 * the device TLV stream so module load callbacks have already
 * registered their kinds (and possibly remapped) by the time the
 * extents are applied; the extents then become the source of truth,
 * overriding whatever per-device replay produced.
 *
 * Cross-boot correctness: kind tag + base_offset are independent of
 * the host buffer's absolute HPA.  Save converts hpa → (kind, offset)
 * via the registry; load resolves (kind, offset) → new HPA via the
 * new boot's registry.  Old hpa-per-page format (v3) is hard-rejected
 * via SNAPSHOT_FILE_VERSION bump.                                     */
typedef struct __attribute__((packed)) {
    UINT32         page_count;     /* pages in this run, > 0 */
    ept_kind_tag_t kind_tag;       /* EPT_KIND_* tag */
    UINT64         gpa_start;      /* first GPA covered (4 KB-aligned) */
    UINT64         base_offset;    /* offset within kind's buffer at gpa_start */
    UINT8          perm;           /* GUEST_PERM_R/W/X bits */
    UINT8          reserved[3];
} ept_extent_t;
_Static_assert(sizeof(ept_extent_t) == 28,
               "EPT extent record must be 28 bytes");

/* ================================================================== */
/* Helpers                                                              */
/* ================================================================== */

static void snap_memcpy(void *dst, const void *src, UINTN n)
{
    UINT8 *d = dst; const UINT8 *s = src;
    while (n--) *d++ = *s++;
}

static void snap_memset(void *dst, UINT8 v, UINTN n)
{
    UINT8 *d = dst;
    while (n--) *d++ = v;
}

/* §snap-name — a snapshot is its file: SNAPSHOT/<name>.SNP (DESIGN-SNAPSHOT-UX §저장소).  Engine
 * slots stay the in-process handle; this table binds each to a name.  Slot 0 = QUICK.SNP · the
 * hibernate slot = HIBERNATE.SNP (both hidden from the list); a slot with no name yet (console
 * `snap save N`, self-tests) is SNAPnnn.SNP.  snapshot_scan rebinds the table from the folder. */
static char    g_slot_name[SNAPSHOT_MAX_SLOTS][SNAPSHOT_LABEL_MAX + 1];
static BOOLEAN g_scanned;

static char up_ascii(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }
static BOOLEAN name_ieq(const char *a, const char *b)
{
    while (*a && *b) if (up_ascii(*a++) != up_ascii(*b++)) return FALSE;
    return *a == *b;
}
static const char *reserved_name(UINT8 slot)
{
    if (slot == 0) return "QUICK";
    if (slot == SNAPSHOT_HIBERNATE_SLOT) return "HIBERNATE";
    return NULL;
}

void snapshot_scan(void)
{
    g_scanned = TRUE;
    for (UINT8 i = 0; i < SNAPSHOT_MAX_SLOTS; i++) g_slot_name[i][0] = 0;
    if (!meta_is_mounted()) return;
    meta_dir_t *d = NULL;
    if (EFI_ERROR(meta_opendir(META_PATH_SNAPSHOT, &d))) return;
    UINT8 next = 1;
    for (;;) {
        meta_dirent_t e; BOOLEAN eof = FALSE;
        if (EFI_ERROR(meta_readdir(d, &e, &eof)) || eof) break;
        if (e.is_dir) continue;
        UINTN n = 0; while (e.name[n]) n++;
        if (n < 5 || !name_ieq(e.name + n - 4, ".SNP")) continue;
        e.name[n - 4] = 0;
        if (n - 4 > SNAPSHOT_LABEL_MAX || name_ieq(e.name, "QUICK") || name_ieq(e.name, "HIBERNATE"))
            continue;
        while (next < SNAPSHOT_MAX_SLOTS && next == SNAPSHOT_HIBERNATE_SLOT) next++;
        if (next >= SNAPSHOT_MAX_SLOTS) {
            serial_printf("[SNAP] more than %d snapshots in SNAPSHOT/ — %a.SNP not listed\n",
                          (INT64)(SNAPSHOT_MAX_SLOTS - 2), e.name);
            continue;
        }
        UINTN i = 0;
        for (; e.name[i] && i < SNAPSHOT_LABEL_MAX; i++) g_slot_name[next][i] = e.name[i];
        g_slot_name[next][i] = 0;
        next++;
    }
    meta_closedir(d);
}

static void scan_once(void) { if (!g_scanned) snapshot_scan(); }

const char *snapshot_slot_name(UINT8 slot)
{
    scan_once();
    if (slot >= SNAPSHOT_MAX_SLOTS) return "";
    const char *r = reserved_name(slot);
    return r ? r : g_slot_name[slot];
}

/* Build "/SNAPSHOT/<name>.SNP" (cap ≥ SNAPSHOT_PATH_MAX). */
static void snapshot_path(char *out, UINT8 slot)
{
    scan_once();
    char num[8] = "SNAP000";
    num[4] = (char)('0' + (slot / 100) % 10);
    num[5] = (char)('0' + (slot / 10) % 10);
    num[6] = (char)('0' + slot % 10);
    const char *name = slot < SNAPSHOT_MAX_SLOTS ? snapshot_slot_name(slot) : "";
    if (!name[0]) name = num;
    const char *pref = META_PATH_SNAPSHOT "/";
    char *p = out;
    while (*pref) *p++ = *pref++;
    while (*name) *p++ = *name++;
    *p++ = '.'; *p++ = 'S'; *p++ = 'N'; *p++ = 'P';
    *p = 0;
}

void snapshot_slot_path(UINT8 slot, char *out, UINTN cap)
{
    char p[SNAPSHOT_PATH_MAX];
    snapshot_path(p, slot);
    UINTN i = 0;
    for (; p[i] && i + 1 < cap; i++) out[i] = p[i];
    if (cap) out[i] = 0;
}

/* Why `name` cannot name a snapshot (NULL = it can).  `self` = the slot being renamed (its own
 * name in another case is fine), 0xFF for a new one. */
const char *snapshot_name_problem(const char *name, UINT8 self)
{
    scan_once();
    UINTN n = 0;
    for (; name[n]; n++) {
        char c = name[n];
        if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7E) return "Use plain letters, digits and punctuation.";
        if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|')
            return "A name cannot contain \\ / : * ? \" < > |";
    }
    if (n == 0) return "Type a name for the snapshot.";
    if (n > SNAPSHOT_LABEL_MAX) return "The name is too long.";
    if (name[0] == ' ' || name[n - 1] == ' ' || name[n - 1] == '.')
        return "A name cannot start with a space or end with a space or a dot.";
    static const char *const dev[] = { "QUICK", "HIBERNATE", "CON", "PRN", "AUX", "NUL",
        "COM1","COM2","COM3","COM4","COM5","COM6","COM7","COM8","COM9",
        "LPT1","LPT2","LPT3","LPT4","LPT5","LPT6","LPT7","LPT8","LPT9" };
    for (UINTN i = 0; i < sizeof dev / sizeof dev[0]; i++)
        if (name_ieq(name, dev[i])) return "That name is reserved.";
    for (UINT8 s = 1; s < SNAPSHOT_MAX_SLOTS; s++)
        if (s != self && g_slot_name[s][0] && name_ieq(g_slot_name[s], name))
            return "A snapshot with that name already exists.";
    return NULL;
}

/* A new snapshot: the lowest free slot, bound to `name` (checked by the caller). 0xFF = full. */
UINT8 snapshot_bind_new(const char *name)
{
    scan_once();
    for (UINT8 s = 1; s < SNAPSHOT_MAX_SLOTS; s++) {
        if (s == SNAPSHOT_HIBERNATE_SLOT || g_slot_name[s][0]) continue;
        UINTN i = 0;
        for (; name[i] && i < SNAPSHOT_LABEL_MAX; i++) g_slot_name[s][i] = name[i];
        g_slot_name[s][i] = 0;
        return s;
    }
    return 0xFF;
}

/* The slot's file was not written after all (a failed / cancelled save) — free its name. */
void snapshot_unbind(UINT8 slot)
{
    if (slot < SNAPSHOT_MAX_SLOTS && !reserved_name(slot)) g_slot_name[slot][0] = 0;
}

EFI_STATUS snapshot_set_label(UINT8 slot, const char *label);   /* below */

/* Rename = rename the file (+ the label in its header, kept equal). */
EFI_STATUS snapshot_rename(UINT8 slot, const char *name)
{
    if (slot >= SNAPSHOT_MAX_SLOTS || reserved_name(slot)) return EFI_INVALID_PARAMETER;
    if (snapshot_name_problem(name, slot)) return EFI_INVALID_PARAMETER;
    char from[SNAPSHOT_PATH_MAX], to[SNAPSHOT_PATH_MAX], keep[SNAPSHOT_LABEL_MAX + 1];
    snapshot_path(from, slot);
    UINTN i = 0;
    for (; g_slot_name[slot][i]; i++) keep[i] = g_slot_name[slot][i];
    keep[i] = 0;
    for (i = 0; name[i] && i < SNAPSHOT_LABEL_MAX; i++) g_slot_name[slot][i] = name[i];
    g_slot_name[slot][i] = 0;
    snapshot_path(to, slot);
    EFI_STATUS st = meta_rename(from, to);
    if (EFI_ERROR(st)) {
        for (i = 0; keep[i]; i++) g_slot_name[slot][i] = keep[i];
        g_slot_name[slot][i] = 0;
        return st;
    }
    snapshot_set_label(slot, name);
    return EFI_SUCCESS;
}

/* Inventory hashes — disk topology, PCI inventory, and CPU feature
 * surface.  All three are wired; mismatch on any rejects the load
 * before any module's load callback runs. */
static UINT32 compute_pci_inventory_hash(void) { return pci_inventory_hash(); }
static UINT32 compute_disk_topology_hash(void) { return topology_hash(); }
static BOOLEAN snapshot_progress_check(meta_file_t *f);

/* ================================================================== */
/* Device registry                                                      */
/* ================================================================== */

static snapshot_device_ops_t *device_list_head;

void snapshot_register(snapshot_device_ops_t *ops)
{
    if (!ops || !ops->name || !ops->magic)
        return;
    for (snapshot_device_ops_t *p = device_list_head; p; p = p->next)
        if (p == ops) return;
    ops->next = device_list_head;
    device_list_head = ops;
}

void snapshot_unregister(snapshot_device_ops_t *ops)
{
    for (snapshot_device_ops_t **pp = &device_list_head; *pp; pp = &(*pp)->next)
        if (*pp == ops) { *pp = ops->next; ops->next = NULL; return; }
}

static snapshot_device_ops_t *find_device(UINT32 magic)
{
    for (snapshot_device_ops_t *p = device_list_head; p; p = p->next)
        if (p->magic == magic) return p;
    return NULL;
}

/* ================================================================== */
/* I/O buffer                                                           */
/* ================================================================== */

/* 512-aligned to satisfy the USB MSC backend's block-sized writes.
 * 8 KB covers every buffered device (largest is ATA at ~3.3 KB).
 * Devices with payloads beyond this (VGA's 8 MB VRAM) use the
 * streaming variant instead of going through this buffer. */
/* 64 KB 버퍼 — 작은 chunk 들의 fatfs cluster overhead 누적을 막기 위해
 * 큰 사이즈.  EPT shadow / 큰 device payload buffered variant 도 함께 수용. */
static UINT8 io_buf[65536] __attribute__((aligned(512)));

/* Second I/O buffer used by snapshot_self_check for parallel reads
 * from two slot files during the byte-level round-trip diff.  Size
 * matches io_buf so SNAP_DIFF_CHUNK = sizeof(io_buf) reads can fully
 * fit — undersizing this caused a silent buffer overflow that
 * corrupted neighbouring statics and produced spurious diff hits. */
static UINT8 io_buf2[65536] __attribute__((aligned(512)));


/* ================================================================== */
/* Header validation                                                    */
/* ================================================================== */

/* ================================================================== */
/* Guest-visible CPU descriptor                                         */
/* ================================================================== */

/* ONE function fills the descriptor, and both save and the load-time
 * comparison call it — so "what we write" and "what we compare against" can
 * never be two quietly different derivations of the same thing. */
static void snapshot_fill_cpu_desc(snapshot_header_v2_t *h)
{
    UINT32 eax = 0, ebx = 0, ecx = 0, edx = 0;

    /* cpuid_compute() is the guest-visible answer, not the host's: it resolves
     * our fixed period-correct table AND the host-capability adaptations
     * layered on top (e.g. VME is masked off on AMD Zen hosts).  That second
     * part is exactly why this is worth recording — it makes the descriptor
     * differ between two of OUR OWN machines, not just across axes. */
    cpuid_compute(0, 0, &eax, &ebx, &ecx, &edx);
    h->cpu_vendor[0] = ebx;
    h->cpu_vendor[1] = edx;
    h->cpu_vendor[2] = ecx;

    cpuid_compute(1, 0, &eax, &ebx, &ecx, &edx);
    h->cpu_signature    = eax;
    h->cpu_features_edx = edx;
    h->cpu_features_ecx = ecx;

    /* The rate the guest's own RDTSC advances at (§guest-tsc) — the part's
     * clock when the backend scales, the host's when it cannot. */
    h->cpu_tsc_khz = gtsc_khz();
}

/* Report every field of the saved CPU descriptor that disagrees with this
 * machine's.  Deliberately NOT a reject — see validate_header's CPUID note.
 * Returns the number of differing fields (0 = agrees or not stated). */
static UINT32 snapshot_warn_cpu_desc(const snapshot_header_v2_t *saved)
{
    /* Not stated: an old snapshot, or an axis that has not filled it in.  Say
     * so rather than inventing a comparison against zeros. */
    if (saved->cpu_signature == 0 && saved->cpu_tsc_khz == 0 &&
        saved->cpu_vendor[0] == 0) {
        serial_print("[SNAP] CPU descriptor: not stated in this file — "
                     "구성이 같은지 이 파일로는 알 수 없다\n");
        return 0;
    }

    snapshot_header_v2_t cur;
    snap_memset(&cur, 0, sizeof(cur));
    snapshot_fill_cpu_desc(&cur);

    UINT32 diffs = 0;
    char sv[13], cv[13];
    for (UINTN i = 0; i < 3; i++) {
        for (UINTN k = 0; k < 4; k++) {
            sv[i * 4 + k] = (char)((saved->cpu_vendor[i] >> (k * 8)) & 0xFF);
            cv[i * 4 + k] = (char)((cur.cpu_vendor[i]   >> (k * 8)) & 0xFF);
        }
    }
    sv[12] = cv[12] = 0;

    if (saved->cpu_vendor[0] != cur.cpu_vendor[0] ||
        saved->cpu_vendor[1] != cur.cpu_vendor[1] ||
        saved->cpu_vendor[2] != cur.cpu_vendor[2]) {
        serial_printf("[SNAP] ★ CPU vendor: saved '%a' vs current '%a'\n", sv, cv);
        diffs++;
    }
    if (saved->cpu_signature != cur.cpu_signature) {
        serial_printf("[SNAP] ★ CPU signature: saved 0x%x vs current 0x%x "
                      "(family/model/stepping)\n",
                      (UINT64)saved->cpu_signature, (UINT64)cur.cpu_signature);
        diffs++;
    }
    if (saved->cpu_features_edx != cur.cpu_features_edx) {
        serial_printf("[SNAP] ★ CPUID.1 EDX: saved 0x%x vs current 0x%x "
                      "(차이 0x%x)\n",
                      (UINT64)saved->cpu_features_edx,
                      (UINT64)cur.cpu_features_edx,
                      (UINT64)(saved->cpu_features_edx ^ cur.cpu_features_edx));
        diffs++;
    }
    if (saved->cpu_features_ecx != cur.cpu_features_ecx) {
        serial_printf("[SNAP] ★ CPUID.1 ECX: saved 0x%x vs current 0x%x\n",
                      (UINT64)saved->cpu_features_ecx,
                      (UINT64)cur.cpu_features_ecx);
        diffs++;
    }
    /* ★The one that silently changes behaviour rather than breaking it.
     *
     * Compared with a 1% tolerance, NOT for equality.  A scaled guest TSC is
     * the part's exact clock, but a backend that cannot scale reports the host
     * rate, which is measured per boot and differs slightly each time — a bare
     * != would fire on every same-axis load of such a file.  What we are asking
     * is whether the CONFIGURATION differs (cpu_mhz, or scaled vs host rate),
     * and a real difference is not subtle. */
    UINT32 lo = (saved->cpu_tsc_khz < cur.cpu_tsc_khz) ? saved->cpu_tsc_khz
                                                       : cur.cpu_tsc_khz;
    UINT32 hi = (saved->cpu_tsc_khz < cur.cpu_tsc_khz) ? cur.cpu_tsc_khz
                                                       : saved->cpu_tsc_khz;
    if (saved->cpu_tsc_khz && cur.cpu_tsc_khz &&
        (hi - lo) > (lo / 100u)) {
        serial_printf("[SNAP] ★ time base: saved %d kHz vs current %d kHz — "
                      "게스트가 재 놓은 딜레이 루프 카운트는 그대로 살아 오고 "
                      "지속시간만 바뀐다\n",
                      (INT64)saved->cpu_tsc_khz, (INT64)cur.cpu_tsc_khz);
        diffs++;
    }
    if (diffs)
        serial_printf("[SNAP] ★ CPU 구성이 %d 항목 다른 채로 재개한다 — 거절이 "
                      "아니라 경고다(D5: 이건 진단용 chimera)\n", (INT64)diffs);
    return diffs;
}

/* "Did the OTHER axis author this file?"  The backend_id list is closed
 * (VM_BACKEND_* in vm.h): 1/2/3 are ours, 4 is the 86Box oracle.  An id we
 * do not know is also foreign — a future axis, not one of ours.
 *
 * ★이것이 «교차 로드» 의 유일한 판정자다.  필드 값이 0 인지로 축을 추측하는
 * 곳이 하나도 없어야 한다.                                                  */
static BOOLEAN snapshot_header_is_foreign(const snapshot_header_v2_t *h)
{
    return !(h->backend_id == VM_BACKEND_SVM ||
             h->backend_id == VM_BACKEND_VMX ||
             h->backend_id == VM_BACKEND_KVM);
}

/* expect_slot == 0xFF means "skip slot_id check" — used by the
 * /SNAPSHOT/SNAPINIT.BIN initial-state path, where the file is sourced
 * from any user slot or from chk-cmd snap-debug (slot_id varies). */
#define SNAPSHOT_EXPECT_SLOT_ANY  0xFFu
static EFI_STATUS validate_header(const snapshot_header_v2_t *h, UINT8 expect_slot)
{
    if (h->magic != SNAPSHOT_FILE_MAGIC) {
        serial_print("[SNAP] Reject: file magic\n");
        return EFI_COMPROMISED_DATA;
    }
    if (h->version != SNAPSHOT_FILE_VERSION) {
        serial_printf("[SNAP] Reject: version %d (want %d)\n",
                      (INT64)h->version, (INT64)SNAPSHOT_FILE_VERSION);
        return EFI_INCOMPATIBLE_VERSION;
    }
    if (expect_slot != SNAPSHOT_EXPECT_SLOT_ANY && h->slot_id != expect_slot) {
        serial_printf("[SNAP] Reject: slot_id %d (want %d)\n",
                      (INT64)h->slot_id, (INT64)expect_slot);
        return EFI_COMPROMISED_DATA;
    }
    if (!h->valid) {
        serial_print("[SNAP] Reject: valid bit clear\n");
        return EFI_COMPROMISED_DATA;
    }
    /* backend_id is informational (SVM/VMX label for the snapshot UI).
     * Cross-backend load works because hw_state, pending_event, and
     * pending_vintr are all stored in backend-neutral form.
     *
     * ★M4 — 그 «정보용» 필드가 한 자리에서만 판정에 쓰인다: 파일을 **어느 축이
     * 썼는가**.  86Box 가 쓴 파일이면 아래 인벤토리 해시 셋은 애초에 그 축이
     * 계산할 수 없는 값이다 (우리 pci_emu 의 내부 인벤토리, 우리 GPT 가상
     * 디스크의 GUID/volser).  0 이 들어 있다고 «어느 축인가» 를 추측하지 않고
     * (0 은 우리 해시의 합법값이다 — feedback_zero_is_never_a_which_axis_sentinel)
     * 축 라벨 자체를 본다.
     *
     * 열어 주는 것은 «우리 호스트 인벤토리» 게이트 셋뿐이다.  파일 magic /
     * 컨테이너 버전 / valid / guest_ram_mb 는 교차 로드에서도 그대로 건다 —
     * 그 넷은 두 축이 똑같이 계산할 수 있고, 틀리면 진짜로 못 읽는다.
     *
     * ★빌드 식별자는 여기 없다 — 일부러 없앤 것이다(2026-08-01).  device
     * snap_save 는 전부 logical-state-only ABI 이고 각 snap_load 가 자기
     * size 를 검증하므로, .efi 를 다시 빌드했다는 사실 자체는 호환성과
     * 무관하다.  호환을 실제로 가르는 건 아래 셋(게스트 RAM/VRAM 크기,
     * PCI 인벤토리, 디스크 토폴로지)과 스냅샷 레이아웃 버전뿐이다.
     * 빌드 해시는 그 판단에 아무 정보도 안 주면서 "재빌드했으니 이 스냅샷은
     * 못 쓴다"는 오판만 유도했다.  다시 넣지 마라 — 레이아웃을 바꿨으면
     * SNAPSHOT_FILE_VERSION 을 올려라. */
    if (h->guest_ram_mb != g_guest_ram_mb) {
        serial_printf("[SNAP] Reject: guest_ram_mb %d (current %d)\n",
                      (INT64)h->guest_ram_mb, (INT64)g_guest_ram_mb);
        return EFI_INCOMPATIBLE_VERSION;
    }
    if (snapshot_header_is_foreign(h)) {
        serial_printf("[SNAP] ★ cross-axis load: backend %d wrote this file — "
                      "vga_vram_mb / pci inventory / disk topology 게이트를 "
                      "건너뛴다 (그 축이 계산할 수 없는 값)\n",
                      (INT64)h->backend_id);
    } else {
        if (h->vga_vram_mb != vga_vram_alloc_mb()) {
            serial_printf("[SNAP] Reject: vga_vram_mb %d (current %d)\n",
                          (INT64)h->vga_vram_mb,
                          (INT64)vga_vram_alloc_mb());
            return EFI_INCOMPATIBLE_VERSION;
        }
        {
            UINT32 cur = compute_pci_inventory_hash();
            if (h->pci_inventory_hash != cur) {
                serial_printf("[SNAP] Reject: pci inventory hash 0x%x (saved) vs 0x%x (current)\n",
                              (UINT64)h->pci_inventory_hash, (UINT64)cur);
                return EFI_INCOMPATIBLE_VERSION;
            }
        }
        {
            UINT32 cur = compute_disk_topology_hash();
            if (h->disk_topology_hash != cur && h->disk_topology_hash != topology_hash_with_usb()) {
                serial_printf("[SNAP] Reject: disk topology hash 0x%x (saved) vs 0x%x (current)\n",
                              (UINT64)h->disk_topology_hash, (UINT64)cur);
                return EFI_INCOMPATIBLE_VERSION;
            }
        }
    }
    /* Host CPUID is intentionally NOT a compatibility gate.  Per principle:
     * snapshots represent guest VM state, and if the guest's view of CPUID
     * differs because the host hardware differs, the right fix is to
     * strengthen our CPUID virtualization (cpuid_handle_exit) so the guest
     * sees a stable feature surface regardless of host — not to reject the
     * load.  See chat history 2026-05-15. */
    return EFI_SUCCESS;
}

/* ================================================================== */
/* Save                                                                 */
/* ================================================================== */

/* Page-granular zero-page RLE encoder / decoder, exported for module
 * save_stream / load_stream callbacks (e.g. VGA VRAM).  guest_mem_base
 * uses the same path through save_memory_stream / load_memory_stream
 * thin wrappers.
 *
 * The chunk size below caps the meta_write/read call inside a data
 * run — values up to a few MB are fine on disk; 64 KB matches the
 * old raw streaming path and keeps stack-buffer expectations identical
 * for the diskio backend. */
#define MEM_CHUNK_BYTES  (64U * 1024U)

static BOOLEAN page_is_zero(const UINT8 *p)
{
    const UINT64 *q = (const UINT64 *)p;
    for (UINTN i = 0; i < GUEST_PAGE_SIZE / sizeof(UINT64); i++)
        if (q[i]) return FALSE;
    return TRUE;
}

/* ---- Page source (§mem-image-is-the-guest-view) ---------------------
 *
 * The encoder below serves two callers whose bytes live in different
 * shapes, so it asks for each page rather than walking one pointer:
 *
 *   · a device module's own buffer (VGA VRAM, PAM staging) — linear
 *   · the GUEST MEMORY IMAGE — which is NOT one buffer.  Our EPT maps the
 *     legacy VGA window to the card's VRAM ('VGAR'), 0xE0000-0xFFFFF to the
 *     system BIOS buffer ('SBIO'), and PAM shadow regions to their own
 *     allocations ('PRD0'..).  A raw guest_mem_base dump reports every one
 *     of those ranges as ZERO.
 *
 * That was invisible on our own axis — nothing reads guest_mem_base there
 * either, so a load put the zeros back into a hole nobody looks in.  It is
 * NOT invisible to a foreign axis: 86Box keeps those ranges inside its one
 * linear `ram[]`, and applies the memory section AFTER the device modules,
 * so our zeros landed on top of the BIOS shadow its i440fx module had just
 * restored correctly.  Measured: `ram[0xF0000]` all-zero after the load,
 * guest wedged in the BIOS with the 40:6C tick frozen; splicing just that
 * 128 KB back in revived it, and zeroing it in a working file killed it.
 *
 * ∴ the image must carry what the GUEST sees at each GPA.  Unmapped pages
 * (hpa=0) keep the guest_mem_base bytes — there is no "what the guest
 * sees" for them, and filling holes with 0xFF would turn large zero runs
 * into full data runs. */
typedef const UINT8 *(*rle_page_src_fn)(const void *ctx, UINT64 idx);

static const UINT8 *rle_src_linear(const void *ctx, UINT64 idx)
{
    return (const UINT8 *)ctx + idx * GUEST_PAGE_SIZE;
}

/* ================================================================== */
/* §owned-ranges — the MOWN module (snapshot.h has the why)            */
/* ================================================================== */

#define OWNED_RANGE_MAX 32

typedef struct __attribute__((packed)) {
    UINT64 gpa;
    UINT64 size;
    char   owner[8];      /* NUL-padded, informational — a reader keys on gpa/size */
} owned_range_v1_t;

static owned_range_v1_t g_owned[OWNED_RANGE_MAX];
static UINT32           g_owned_n;

void snapshot_declare_owned_range(UINT64 gpa, UINT64 size, const char *owner)
{
    if (size == 0) return;
    for (UINT32 i = 0; i < g_owned_n; i++)              /* idempotent */
        if (g_owned[i].gpa == gpa && g_owned[i].size == size) return;
    if (g_owned_n >= OWNED_RANGE_MAX) {
        serial_printf("[SNAP] ★ owned-range table full — '%a' %lx+%lx NOT declared; a "
                      "receiver will apply the memory image over it\n",
                      owner ? owner : "?", gpa, size);
        return;
    }
    owned_range_v1_t *r = &g_owned[g_owned_n++];
    r->gpa = gpa; r->size = size;
    /* Copy up to 7 chars and stop AT the NUL — reading past it walks off the
     * string literal (the first cut did, and the field came out "i440fx\0[" ). */
    for (int i = 0; i < 8; i++) r->owner[i] = 0;
    if (owner) for (int i = 0; i < 7 && owner[i]; i++) r->owner[i] = owner[i];
}

static UINT32 owned_snap_size_fn(void)
{
    return (UINT32)(4 + g_owned_n * sizeof(owned_range_v1_t));
}

static void owned_snap_save(void *buf)
{
    UINT8 *p = (UINT8 *)buf;
    UINT32 n = g_owned_n;
    memcpy(p, &n, 4);
    memcpy(p + 4, g_owned, n * sizeof(owned_range_v1_t));
}

static EFI_STATUS owned_snap_load(const void *buf, UINT32 size)
{
    /* Nothing to restore — the ranges are a property of THIS machine's chipset,
     * not of the saved state.  The module exists so the RECEIVER learns which
     * GPAs the memory image must not be applied over; our own loader already
     * lands those bytes in a hole nobody reads.  Validate and move on. */
    UINT32 n = 0;
    if (size < 4) return EFI_COMPROMISED_DATA;
    memcpy(&n, buf, 4);
    if (size != 4 + n * sizeof(owned_range_v1_t)) return EFI_COMPROMISED_DATA;
    return EFI_SUCCESS;
}

static snapshot_device_ops_t owned_snap_ops = {
    .name        = "owned",
    .magic       = 0x4E574F4DU,    /* 'MOWN' */
    .version     = 1,
    .size        = owned_snap_size_fn,
    .save        = owned_snap_save,
    .load        = owned_snap_load,
};

void snapshot_register_owned_module(void);
void snapshot_register_owned_module(void) { snapshot_register(&owned_snap_ops); }

static const UINT8 *guest_page_src(const void *ctx, UINT64 idx)
{
    (void)ctx;
    const UINT8 *hpa = (const UINT8 *)(UINTN)guest_pages[idx];
    return hpa ? hpa : ((const UINT8 *)guest_mem_base + idx * GUEST_PAGE_SIZE);
}

static EFI_STATUS save_pages_rle_core(meta_file_t *f, UINT64 total_pages,
                                      rle_page_src_fn src_of, const void *ctx)
{
    UINT64 idx = 0;
    while (idx < total_pages) {
        UINT64 z = 0;
        while (idx + z < total_pages && page_is_zero(src_of(ctx, idx + z)))
            z++;
        UINT64 d = 0;
        while (idx + z + d < total_pages && !page_is_zero(src_of(ctx, idx + z + d)))
            d++;

        UINT32 hdr[2] = { (UINT32)z, (UINT32)d };
        EFI_STATUS st = meta_write(f, hdr, sizeof(hdr));
        if (EFI_ERROR(st)) return st;

        /* Data run.  Pages in a run need not be contiguous in HOST memory
         * (the guest image stitches MAIN / VRAM / BIOS buffers), so write
         * maximal contiguous spans, capped at MEM_CHUNK_BYTES.  For a linear
         * source every span hits the cap — identical writes to the old
         * flat-pointer loop, so the bytes on disk do not move. */
        for (UINT64 p = 0; p < d; ) {
            const UINT8 *start = src_of(ctx, idx + z + p);
            UINT64 n = 1;
            while (p + n < d &&
                   (n + 1) * GUEST_PAGE_SIZE <= MEM_CHUNK_BYTES &&
                   src_of(ctx, idx + z + p + n) == start + n * GUEST_PAGE_SIZE)
                n++;
            st = meta_write(f, start, n * GUEST_PAGE_SIZE);
            if (EFI_ERROR(st)) return st;
            p += n;
            /* Progress callback per chunk — UI 가 진행바 갱신 + Esc
             * cancel 검사. */
            if (snapshot_progress_check(f)) return EFI_ABORTED;
        }
        idx += z + d;
        /* Zero-run 만 있는 fast path — 진행이 안 보이지만 callback 호출
         * (사용자 입력 dispatch 위해). */
        if (d == 0 && snapshot_progress_check(f)) return EFI_ABORTED;
    }
    return EFI_SUCCESS;
}

static UINT64 estimate_pages_rle_core(UINT64 total_pages,
                                      rle_page_src_fn src_of, const void *ctx)
{
    UINT64 idx = 0;
    UINT64 bytes = 0;
    while (idx < total_pages) {
        UINT64 z = 0;
        while (idx + z < total_pages && page_is_zero(src_of(ctx, idx + z)))
            z++;
        UINT64 d = 0;
        while (idx + z + d < total_pages && !page_is_zero(src_of(ctx, idx + z + d)))
            d++;
        bytes += sizeof(UINT32) * 2 + d * GUEST_PAGE_SIZE;
        idx += z + d;
    }
    return bytes;
}

EFI_STATUS snapshot_save_pages_rle(meta_file_t *f, const UINT8 *src,
                                   UINT64 total_bytes)
{
    if ((total_bytes & (GUEST_PAGE_SIZE - 1)) != 0)
        return EFI_INVALID_PARAMETER;
    return save_pages_rle_core(f, total_bytes / GUEST_PAGE_SIZE,
                               rle_src_linear, src);
}

UINT64 snapshot_estimate_pages_rle(const UINT8 *src, UINT64 total_bytes)
{
    if ((total_bytes & (GUEST_PAGE_SIZE - 1)) != 0)
        return 0;
    return estimate_pages_rle_core(total_bytes / GUEST_PAGE_SIZE,
                                   rle_src_linear, src);
}

/* The guest-memory image.  ★NOT `snapshot_save_pages_rle(guest_mem_base)` —
 * see guest_page_src above for why the two differ and what it cost.
 *
 * The load side stays a plain linear write into guest_mem_base: the pages
 * we now emit for VGAR/SBIO/PRDn land in the MAIN hole nobody reads, and
 * the real content is restored by the owning device module (VGA VRAM,
 * i440fx PAM regions) or rebuilt at boot (BIOS ROM).  The round trip is
 * still byte-identical because the next save re-reads the same page
 * sources, not what the load happened to write. */
static EFI_STATUS save_memory_stream(meta_file_t *f)
{
    return save_pages_rle_core(f, g_guest_ram_size / GUEST_PAGE_SIZE,
                               guest_page_src, NULL);
}

static UINT64 estimate_memory_stream(void)
{
    return estimate_pages_rle_core(g_guest_ram_size / GUEST_PAGE_SIZE,
                                   guest_page_src, NULL);
}

/* ================================================================== */
/* Page-source registry (E3)                                           */
/*                                                                     */
/* Each EPT-affecting host buffer registers itself with a 4-byte ASCII */
/* tag and its current-boot (base, size).  Save converts each non-zero */
/* HPA in guest_pages[] into (kind, offset) by linear lookup; load      */
/* resolves (kind, offset) into the new boot's HPA via the same table. */
/* Cross-boot correctness comes from each device re-registering its    */
/* kind in the new boot before ept_shadow load runs.                    */
/* ================================================================== */

#define EPT_KIND_MAX  32U

typedef struct {
    ept_kind_tag_t tag;
    UINT64         base_hpa;
    UINT64         size_bytes;
} ept_kind_entry_t;

static ept_kind_entry_t kind_table[EPT_KIND_MAX];
static UINTN            kind_count;

void ept_kind_register(ept_kind_tag_t tag, UINT64 base_hpa, UINT64 size_bytes)
{
    if (tag == 0 || tag == EPT_KIND_UNMP || size_bytes == 0) {
        serial_printf("[SNAP] kind register rejected: tag=%x size=%d\n",
                      (UINT64)tag, (INT64)size_bytes);
        return;
    }
    /* Idempotent update for the same tag — load_stream paths that
     * re-allocate their buffer in a new boot rely on this. */
    for (UINTN i = 0; i < kind_count; i++) {
        if (kind_table[i].tag == tag) {
            kind_table[i].base_hpa   = base_hpa;
            kind_table[i].size_bytes = size_bytes;
            return;
        }
    }
    if (kind_count >= EPT_KIND_MAX) {
        serial_printf("[SNAP] kind table full, dropping tag %x\n", (UINT64)tag);
        return;
    }
    kind_table[kind_count].tag        = tag;
    kind_table[kind_count].base_hpa   = base_hpa;
    kind_table[kind_count].size_bytes = size_bytes;
    kind_count++;
}

void ept_kind_unregister(ept_kind_tag_t tag)
{
    for (UINTN i = 0; i < kind_count; i++) {
        if (kind_table[i].tag == tag) {
            for (UINTN j = i + 1; j < kind_count; j++)
                kind_table[j - 1] = kind_table[j];
            kind_count--;
            return;
        }
    }
}

/* HPA → (kind, offset).  Returns FALSE if no kind owns this HPA. */
static BOOLEAN ept_kind_lookup_hpa(UINT64 hpa, ept_kind_tag_t *out_tag,
                                   UINT64 *out_offset)
{
    for (UINTN i = 0; i < kind_count; i++) {
        UINT64 base = kind_table[i].base_hpa;
        UINT64 end  = base + kind_table[i].size_bytes;
        if (hpa >= base && hpa < end) {
            *out_tag    = kind_table[i].tag;
            *out_offset = hpa - base;
            return TRUE;
        }
    }
    return FALSE;
}

/* (kind, offset) → HPA.  Returns FALSE if kind not registered or
 * offset out of range. */
static BOOLEAN ept_kind_resolve(ept_kind_tag_t tag, UINT64 offset,
                                UINT64 *out_hpa)
{
    for (UINTN i = 0; i < kind_count; i++) {
        if (kind_table[i].tag == tag) {
            if (offset >= kind_table[i].size_bytes) return FALSE;
            *out_hpa = kind_table[i].base_hpa + offset;
            return TRUE;
        }
    }
    return FALSE;
}

/* Auto-register MAIN — guest RAM.  Idempotent, so safe to call from
 * any save/load entry point. */
static void ept_kind_register_main(void)
{
    ept_kind_register(EPT_KIND_MAIN, (UINT64)(UINTN)guest_mem_base,
                      g_guest_ram_size);
}

/* ================================================================== */
/* EPT shadow save / load — extent records (v4)                        */
/*                                                                     */
/* The save scans guest_pages[] / guest_pages_perm[] page-by-page and  */
/* coalesces consecutive pages sharing (kind, perm) with monotonic      */
/* offset into a single ept_extent_t.  In typical states this yields   */
/* ~30-50 records (≈ 1 KB on disk) regardless of guest RAM size.       */
/*                                                                     */
/* The load reads records sequentially, resolves (kind, offset) to the */
/* current boot's HPA, and calls remap_page for each page in the run.  */
/* Records cover every guest page (including UNMP runs) — no implicit  */
/* gaps — so the saved PT is the exclusive source of truth post-load,  */
/* overriding any device load_stream's prior remap_page calls.          */
/* ================================================================== */

/* A pending run accumulator.  Flushed when run breaks or scan ends. */
typedef struct {
    BOOLEAN        active;
    UINT32         page_count;
    ept_kind_tag_t kind_tag;
    UINT64         gpa_start;
    UINT64         base_offset;
    UINT8          perm;
} ept_run_t;

/* Classify guest_pages[idx] into (kind, offset).  Sets out_tag=UNMP for
 * unmapped (hpa=0 & perm=0).  Returns FALSE on lookup failure (HPA
 * doesn't fall in any registered kind) so the caller can FATAL.        */
static BOOLEAN classify_page(UINTN idx, ept_kind_tag_t *out_tag,
                             UINT64 *out_offset, UINT8 *out_perm)
{
    UINT64 hpa  = (UINT64)(UINTN)guest_pages[idx];
    UINT8  perm = guest_pages_perm[idx];
    {   /* §cl-shadow — 그림자가 선 A0000 쪽은 저장 때 꺼져 (snapshot_write_stream 머리) 원래 사상으로 돌아간다.  그 전에 도는
         * 크기 어림 (진행 막대 · 다른 스레드) 은 그 원래 사상으로 센다. */
        extern UINT64 cirrus_shadow_orig_hva(UINT64 hva);
        UINT64 o_ = cirrus_shadow_orig_hva(hpa);
        if (o_) { hpa = o_; perm = 0; }
    }
    *out_perm = perm;
    if (hpa == 0 && perm == 0) {
        *out_tag    = EPT_KIND_UNMP;
        *out_offset = 0;
        return TRUE;
    }
    if (!ept_kind_lookup_hpa(hpa, out_tag, out_offset)) {
        UINT64 gpa = (UINT64)idx << GUEST_PAGE_SHIFT;
        serial_printf("[SNAP] FATAL: gpa=0x%x hpa=%x has no kind owner\n",
                      gpa, hpa);
        return FALSE;
    }
    return TRUE;
}

static EFI_STATUS flush_run(meta_file_t *f, ept_run_t *r)
{
    if (!r->active || r->page_count == 0) return EFI_SUCCESS;
    ept_extent_t rec;
    rec.page_count   = r->page_count;
    rec.kind_tag     = r->kind_tag;
    rec.gpa_start    = r->gpa_start;
    rec.base_offset  = r->base_offset;
    rec.perm         = r->perm;
    rec.reserved[0]  = 0;
    rec.reserved[1]  = 0;
    rec.reserved[2]  = 0;
    r->active = FALSE;
    r->page_count = 0;
    return meta_write(f, &rec, sizeof(rec));
}

static UINT64 estimate_ept_shadow_bytes(void)
{
    /* One pass scan: count how many records the save would emit.  Run
     * boundary rules match save_ept_shadow exactly. */
    ept_kind_register_main();
    UINTN total = g_guest_num_pages;
    UINT64 record_count = 0;
    BOOLEAN in_run = FALSE;
    ept_kind_tag_t cur_tag = 0;
    UINT64 cur_next_offset = 0;
    UINT8  cur_perm = 0;

    for (UINTN idx = 0; idx < total; idx++) {
        ept_kind_tag_t tag;
        UINT64 offset;
        UINT8  perm;
        if (!classify_page(idx, &tag, &offset, &perm)) {
            /* Unowned HPA — same FATAL the save will hit; estimate is
             * upper-bound so we just count it as a fresh run. */
            in_run = FALSE;
        }
        if (in_run && tag == cur_tag && perm == cur_perm &&
            (tag == EPT_KIND_UNMP || offset == cur_next_offset)) {
            cur_next_offset += GUEST_PAGE_SIZE;
        } else {
            record_count++;
            in_run = TRUE;
            cur_tag = tag;
            cur_perm = perm;
            cur_next_offset = offset + GUEST_PAGE_SIZE;
        }
    }
    /* Plus a UINT64 trailer (terminator/length, see save layout). */
    return record_count * sizeof(ept_extent_t) + sizeof(UINT64);
}

static EFI_STATUS save_ept_shadow(meta_file_t *f)
{
    /* Length prefix is patched after the run scan completes — first
     * write the count placeholder, then records, then seek back. */
    UINT64 count_pos = meta_tell(f);
    UINT64 record_count = 0;
    EFI_STATUS st = meta_write(f, &record_count, sizeof(record_count));
    if (EFI_ERROR(st)) return st;

    ept_kind_register_main();

    UINTN total = g_guest_num_pages;
    ept_run_t run = { 0 };

    for (UINTN idx = 0; idx < total; idx++) {
        ept_kind_tag_t tag;
        UINT64 offset;
        UINT8  perm;
        if (!classify_page(idx, &tag, &offset, &perm))
            return EFI_DEVICE_ERROR;

        UINT64 gpa = (UINT64)idx << GUEST_PAGE_SHIFT;
        BOOLEAN can_extend = run.active &&
                             tag == run.kind_tag &&
                             perm == run.perm &&
                             (tag == EPT_KIND_UNMP ||
                              offset == run.base_offset +
                                        (UINT64)run.page_count * GUEST_PAGE_SIZE);
        if (can_extend) {
            run.page_count++;
        } else {
            st = flush_run(f, &run);
            if (EFI_ERROR(st)) return st;
            if (run.page_count == 0 && run.active) {
                /* flush noop; ok */
            }
            run.active      = TRUE;
            run.page_count  = 1;
            run.kind_tag    = tag;
            run.gpa_start   = gpa;
            run.base_offset = (tag == EPT_KIND_UNMP) ? 0 : offset;
            run.perm        = perm;
            record_count++;
        }
    }
    st = flush_run(f, &run);
    if (EFI_ERROR(st)) return st;

    /* Patch the length prefix at the section start. */
    UINT64 end_pos = meta_tell(f);
    st = meta_seek(f, count_pos);
    if (EFI_ERROR(st)) return st;
    st = meta_write(f, &record_count, sizeof(record_count));
    if (EFI_ERROR(st)) return st;
    st = meta_seek(f, end_pos);
    if (EFI_ERROR(st)) return st;

    serial_printf("[SNAP] EPT extents: %d records (%d KB)\n",
                  (INT64)record_count,
                  (INT64)((record_count * sizeof(ept_extent_t)) / 1024));
    return EFI_SUCCESS;
}

static EFI_STATUS load_ept_shadow(meta_file_t *f)
{
    ept_kind_register_main();

    UINT64 record_count = 0;
    UINTN got = 0;
    EFI_STATUS st = meta_read(f, &record_count, sizeof(record_count), &got);
    if (EFI_ERROR(st)) return st;
    if (got != sizeof(record_count)) return EFI_END_OF_FILE;

    UINT64 covered_pages = 0;
    const UINT64 total_pages = g_guest_num_pages;

    /* ★An EMPTY extent stream means "I assert nothing about the guest-physical
     * map" — keep whatever the device replay above derived.  86Box writes this
     * because it has no EPT at all (design §미해결): its memory model is a flat
     * ram[] plus mem_mapping_t routing that its own device loads rebuild.
     *
     * This is a record COUNT, not a which-axis guess: our own saver always
     * emits one record per extent and the guest always has at least one, so 0
     * records can only mean "the section is deliberately empty".  Falling
     * through to the coverage check below would reject it as under-covered.  */
    if (record_count == 0) {
        serial_print("[SNAP] EPT extent stream empty — 장치 replay 가 유도한 "
                     "매핑을 그대로 둔다\n");
        return EFI_SUCCESS;
    }

    for (UINT64 r = 0; r < record_count; r++) {
        ept_extent_t rec;
        st = meta_read(f, &rec, sizeof(rec), &got);
        if (EFI_ERROR(st)) return st;
        if (got != sizeof(rec)) return EFI_END_OF_FILE;

        if (rec.page_count == 0) {
            serial_print("[SNAP] EPT extent: zero page_count\n");
            return EFI_COMPROMISED_DATA;
        }
        if ((rec.gpa_start & (GUEST_PAGE_SIZE - 1)) != 0 ||
            (rec.base_offset & (GUEST_PAGE_SIZE - 1)) != 0) {
            serial_print("[SNAP] EPT extent: misaligned gpa/offset\n");
            return EFI_COMPROMISED_DATA;
        }
        UINT64 first_page = rec.gpa_start >> GUEST_PAGE_SHIFT;
        if (first_page + rec.page_count > total_pages) {
            serial_printf("[SNAP] EPT extent overflow: gpa=0x%x count=%d\n",
                          rec.gpa_start, (INT64)rec.page_count);
            return EFI_COMPROMISED_DATA;
        }

        if (rec.kind_tag == EPT_KIND_UNMP) {
            for (UINT32 i = 0; i < rec.page_count; i++) {
                UINT64 gpa = rec.gpa_start + (UINT64)i * GUEST_PAGE_SIZE;
                vcpu->ops->remap_page(vcpu, gpa, 0, FALSE, FALSE, FALSE);
            }
        } else {
            UINT64 base_hpa = 0;
            if (!ept_kind_resolve(rec.kind_tag, rec.base_offset, &base_hpa)) {
                serial_printf(
                    "[SNAP] EPT extent: kind=%x offset=0x%x not registered\n",
                    (UINT64)rec.kind_tag, rec.base_offset);
                return EFI_COMPROMISED_DATA;
            }
            BOOLEAN rd = (rec.perm & GUEST_PERM_R) != 0;
            BOOLEAN wr = (rec.perm & GUEST_PERM_W) != 0;
            BOOLEAN ex = (rec.perm & GUEST_PERM_X) != 0;
            for (UINT32 i = 0; i < rec.page_count; i++) {
                UINT64 gpa = rec.gpa_start  + (UINT64)i * GUEST_PAGE_SIZE;
                UINT64 hpa = base_hpa       + (UINT64)i * GUEST_PAGE_SIZE;
                vcpu->ops->remap_page(vcpu, gpa, hpa, rd, wr, ex);
            }
        }
        covered_pages += rec.page_count;
    }

    if (covered_pages != total_pages) {
        serial_printf("[SNAP] EPT extents covered %d / %d pages\n",
                      (INT64)covered_pages, (INT64)total_pages);
        return EFI_COMPROMISED_DATA;
    }
    serial_printf("[SNAP] EPT extents applied: %d records, %d pages\n",
                  (INT64)record_count, (INT64)covered_pages);
    return EFI_SUCCESS;
}

static EFI_STATUS save_one_device(meta_file_t *f, snapshot_device_ops_t *ops)
{
    UINT32 sz = ops->size ? ops->size() : 0;
    UINT64 t_start = tsc_rdtsc();

    /* Write TLV header first — payload follows in either buffered or
     * streaming form.  For save_stream the recorded size is the
     * uncompressed estimate from ops->size() and gets patched in
     * place after the stream completes. */
    UINT64 hdr_pos = meta_tell(f);
    snapshot_tlv_hdr_t th;
    th.magic       = ops->magic;
    th.version     = ops->version;
    th.fingerprint = ops->fingerprint ? ops->fingerprint() : 0;
    th.size        = sz;
    EFI_STATUS st = meta_write(f, &th, sizeof(th));
    if (EFI_ERROR(st)) return st;
    if (sz == 0) {
        UINT64 dt_us = tsc_to_us(tsc_rdtsc() - t_start);
        if (dt_us > 10000)
            serial_printf("[SNAP] dev %a: %d ms\n", ops->name,
                          (INT64)((dt_us + 500) / 1000));
        return EFI_SUCCESS;
    }

    /* Streaming variant — module writes directly via meta_write.  Byte
     * count is variable (e.g. RLE-compressed payloads); capture the
     * delta and patch TLV.size so on-disk size reflects actual bytes. */
    if (ops->save_stream) {
        UINT64 payload_start = meta_tell(f);
        st = ops->save_stream(f);
        if (EFI_ERROR(st)) return st;
        UINT64 payload_end = meta_tell(f);
        UINT64 actual = payload_end - payload_start;
        if (actual != sz) {
            if (actual > 0xFFFFFFFFU) {
                serial_printf("[SNAP] %a payload %d > UINT32_MAX\n",
                              ops->name, (INT64)actual);
                return EFI_BUFFER_TOO_SMALL;
            }
            th.size = (UINT32)actual;
            st = meta_seek(f, hdr_pos);
            if (EFI_ERROR(st)) return st;
            st = meta_write(f, &th, sizeof(th));
            if (EFI_ERROR(st)) return st;
            st = meta_seek(f, payload_end);
            if (EFI_ERROR(st)) return st;
        }
        UINT64 dt_us = tsc_to_us(tsc_rdtsc() - t_start);
        if (dt_us > 10000)
            serial_printf("[SNAP] dev %a: %d ms (%d KB)\n", ops->name,
                          (INT64)((dt_us + 500) / 1000),
                          (INT64)((actual + 1023) / 1024));
        return EFI_SUCCESS;
    }

    /* Buffered variant — must fit in workbuf. */
    if (sz > sizeof(io_buf)) {
        serial_printf("[SNAP] %a payload %d > workbuf %d (no save_stream)\n",
                      ops->name, (INT64)sz, (INT64)sizeof(io_buf));
        return EFI_BUFFER_TOO_SMALL;
    }
    snap_memset(io_buf, 0, sz);
    if (ops->save) ops->save(io_buf);
    st = meta_write(f, io_buf, sz);
    UINT64 dt_us = tsc_to_us(tsc_rdtsc() - t_start);
    if (dt_us > 10000)
        serial_printf("[SNAP] dev %a: %d ms (%d KB)\n", ops->name,
                      (INT64)((dt_us + 500) / 1000),
                      (INT64)((sz + 1023) / 1024));
    return st;
}

/* Forward decl — definition + setter live with the metadata API after
 * snapshot_delete.  snapshot_save consumes pending_meta when set. */
static struct {
    BOOLEAN set;
    char    label[40];
    UINT8   mode_kind;
    UINT8   mode_bpp;
    UINT32  mode_w;
    UINT32  mode_h;
} pending_meta;

/* Thumbnail pending buffer — UI 가 capture 다운스케일 결과 (가변 w×h
 * RGB888 packed) 를 set_pending_thumb 으로 넘기면 여기 보관.  buf 는
 * MAX 사이즈로 reserve, 실 사용은 w*h*3.  snapshot_save 가 file 끝에
 * 박고 consumed.  BSS 147 KB. */
static struct {
    BOOLEAN set;
    UINT32  w, h;
    UINT8   buf[SNAPSHOT_THUMB_MAX_BYTES];
} pending_thumb;

/* Progress callback — snapshot_save 가 무거운 단계 사이마다 호출.
 * cb 가 FALSE 반환 시 save 가 즉시 abort + partial 파일 삭제. */
static snapshot_progress_cb_t g_progress_cb;
static void                  *g_progress_arg;

void snapshot_set_progress_cb(snapshot_progress_cb_t cb, void *arg)
{
    g_progress_cb  = cb;
    g_progress_arg = arg;
}

/* Helper — save 함수 내부에서 진행 상황 + cancel 검사.
 * file pointer 받아 meta_tell 호출.  cancel 시 TRUE 반환 (호출자는
 * cleanup 후 EFI_ABORTED return). */
/* §snap-progress — a deferred save/load runs on the vCPU thread, but the callback draws the
 * progress box, presents and reads Esc: host UI work that belongs to the thread that asked.
 * Run there, it raced the present thread (present_frame without the lock) and could stall the
 * save mid-RAM until the requester's timeout — the «Quick save failed» + a 138 MB prealloc'd
 * QUICK.SNP left behind (2026-11-22).  So while deferred, the vCPU only posts the position and
 * reads the cancel flag; snapshot_defer_to_vcpu's wait loop calls the callback. */
static volatile BOOLEAN g_prog_deferred;
static volatile UINT64  g_prog_pos;
static volatile BOOLEAN g_prog_cancel;
/* §load-cancel — a load reads the whole file into memory first (cancellable: the guest is not
 * touched yet), then applies it from memory; the apply cannot stop halfway. */
static BOOLEAN          g_prog_no_cancel;

/* SNAP_SLOW_MS_PER_MB=<n> (test knob) — a slow disk: each MB of snapshot I/O takes n ms more, so
 * the Esc cancel of a save · load can be tried on a small guest (§snap-progress). */
static void snap_slow_io(UINT64 pos)
{
    static int knob = -1;
    static UINT64 last;
    if (knob < 0) { const char *e = getenv("SNAP_SLOW_MS_PER_MB"); knob = e ? atoi(e) : 0; }
    if (!knob) return;
    if (pos < last) last = 0;
    UINT64 d = pos - last;
    last = pos;
    if (d) usleep((useconds_t)((d * (UINT64)knob * 1000U) >> 20));
}

static BOOLEAN snapshot_progress_check(meta_file_t *f)
{
    if (!g_progress_cb || g_prog_no_cancel) return FALSE;   /* no callback = no cancel */
    UINT64 pos = meta_tell(f);
    snap_slow_io(pos);
    if (g_prog_deferred) {
        __atomic_store_n(&g_prog_pos, pos, __ATOMIC_RELAXED);
        return __atomic_load_n(&g_prog_cancel, __ATOMIC_ACQUIRE);
    }
    BOOLEAN cont = g_progress_cb(pos, g_progress_arg);
    return !cont;       /* TRUE = cancel requested */
}

/* "YYYY-MM-DD HH:MM:SS" 형식으로 buf (24 byte 이상) 에 채움 — 호스트 시각
 * (local time).  실패 시 buf[0]=0. */
static void append_2digit(char *out, UINT32 *i, UINT32 cap, UINT32 v)
{
    if (*i + 2 >= cap) return;
    out[(*i)++] = (char)('0' + (v / 10) % 10);
    out[(*i)++] = (char)('0' + v % 10);
}
static void format_wall_time(char *buf, UINT32 cap)
{
    if (cap < 1) return;
    buf[0] = 0;
    time_t now = time(NULL);
    struct tm tmv;
    if (!localtime_r(&now, &tmv)) return;

    /* "YYYY-MM-DD HH:MM:SS" */
    UINT32 i = 0;
    if (i + 4 < cap) {
        UINT32 y = (UINT32)(tmv.tm_year + 1900);
        buf[i++] = (char)('0' + (y / 1000) % 10);
        buf[i++] = (char)('0' + (y / 100)  % 10);
        buf[i++] = (char)('0' + (y / 10)   % 10);
        buf[i++] = (char)('0' +  y         % 10);
    }
    if (i < cap) buf[i++] = '-';
    append_2digit(buf, &i, cap, (UINT32)(tmv.tm_mon + 1));
    if (i < cap) buf[i++] = '-';
    append_2digit(buf, &i, cap, (UINT32)tmv.tm_mday);
    if (i < cap) buf[i++] = ' ';
    append_2digit(buf, &i, cap, (UINT32)tmv.tm_hour);
    if (i < cap) buf[i++] = ':';
    append_2digit(buf, &i, cap, (UINT32)tmv.tm_min);
    if (i < cap) buf[i++] = ':';
    append_2digit(buf, &i, cap, (UINT32)tmv.tm_sec);
    if (i < cap) buf[i] = 0;
    else         buf[cap - 1] = 0;
}

/* Core serializer: write the full snapshot byte stream to an already-open
 * meta_file (FAT- or RAM-backed).  Does NOT open/close f.  On failure it
 * resets any consumed pending meta/thumb and returns the error; the caller
 * closes f (and, for a path, unlinks the partial file). */
static EFI_STATUS snapshot_write_stream(meta_file_t *f, UINT8 slot_id,
                                        BOOLEAN consume_pending)
{
    UINT64 save_t0 = tsc_rdtsc();
    EFI_STATUS st;
    {   extern void cirrus_shadow_off(void); cirrus_shadow_off(); }   /* §cl-shadow — 그림자 쪽은 어느 종류에도 없다: VRAM · 정본 사상으로 */

    UINT64 mem_size = g_guest_ram_size;
    /* Header + hw_state + memory + 4 MB device-section reserve.        *
     * meta_prealloc reduces fragmentation on large sequential writes.  *
     * Soft-fails OK — file simply ends up fragmented.                  */
    UINT64 prealloc_size = SNAPSHOT_HEADER_SIZE + SNAPSHOT_HW_SIZE +
                           mem_size + 4U * 1024U * 1024U;
    (void)meta_prealloc(f, prealloc_size);
    st = meta_seek(f, 0);
    if (EFI_ERROR(st)) goto fail;

    /* ---- Build header in stack copy (rewritten at end with file_size) ---- */
    snapshot_header_v2_t hdr;
    snap_memset(&hdr, 0, sizeof(hdr));
    hdr.magic      = SNAPSHOT_FILE_MAGIC;
    hdr.version    = SNAPSHOT_FILE_VERSION;
    hdr.slot_id    = slot_id;
    hdr.valid      = 1;
    hdr.backend_id = vcpu->ops->backend_id;

    UINT32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    hdr.timestamp_tsc     = ((UINT64)hi << 32) | lo;
    hdr.save_wall_seconds = 0;  /* epoch — UEFI RT 에서 직접 받기엔 변환 부담,
                                   string 으로 saved_time_str 에 박음. */
    format_wall_time(hdr.saved_time_str, sizeof(hdr.saved_time_str));

    /* Layout: header → hw → devices → memory.  Memory is the raw
     * guest_mem_base dump (independent of EPT/NPT mapping), so the
     * order of devices vs memory is no longer load-correctness
     * sensitive — devices first is kept for log readability and
     * because the device section is small enough to land in cache. */
    hdr.guest_ram_mb          = g_guest_ram_mb;
    hdr.vga_vram_mb           = vga_vram_alloc_mb();
    hdr.hw_state_offset       = SNAPSHOT_HEADER_SIZE;
    hdr.hw_state_size         = SNAPSHOT_HW_SIZE;
    hdr.device_section_offset = SNAPSHOT_HEADER_SIZE + SNAPSHOT_HW_SIZE;
    hdr.ept_shadow_offset     = 0;  /* Patched after device section */
    hdr.ept_shadow_size       = 0;  /* Patched after save_ept_shadow */
    hdr.memory_offset         = 0;  /* Patched after EPT shadow */
    hdr.memory_size           = mem_size;
    hdr.file_size             = 0;  /* Patched below */

    /* CPU state capture is live-window-safe by construction now: the six
     * software GPRs below go through the v->ops accessors, and the
     * hw_state blob is composed by the active backend's save_hw_state
     * (the JIT marshals its register file directly — no VMCB
     * sync side effect).  History: a raw vcpu->gprs + raw-VMCB-copy
     * capture here tore a UI save against live RAM (#GP / RTE 216 on
     * resume — 40fbec1, 963fa40, and the marshaller commit). */

    /* The six software GPRs go through the v->ops accessors so the
     * ACTIVE backend's register file is captured (§2.7 (B)) — raw
     * vcpu->gprs is just the HW backend's container.  R8-R15 have no
     * accessor (our 16/32-bit guests never touch them; the JIT
     * doesn't model them) and stay raw container reads. */
    guest_gprs_t *gprs = &vcpu->gprs;
    hdr.rbx = vcpu_gpr(vcpu, VM_GPR_RBX); hdr.rcx = vcpu_gpr(vcpu, VM_GPR_RCX);
    hdr.rdx = vcpu_gpr(vcpu, VM_GPR_RDX); hdr.rsi = vcpu_gpr(vcpu, VM_GPR_RSI);
    hdr.rdi = vcpu_gpr(vcpu, VM_GPR_RDI); hdr.rbp = vcpu_gpr(vcpu, VM_GPR_RBP);
    hdr.r8  = gprs->r8;  hdr.r9  = gprs->r9;
    hdr.r10 = gprs->r10; hdr.r11 = gprs->r11;
    hdr.r12 = gprs->r12; hdr.r13 = gprs->r13;
    hdr.r14 = gprs->r14; hdr.r15 = gprs->r15;
    {
        vm_event_t evt;
        vcpu->ops->get_event(vcpu, &evt);
        hdr.pending_event_valid       = evt.valid;
        hdr.pending_event_vector      = evt.vector;
        hdr.pending_event_kind        = evt.kind;
        hdr.pending_event_ec_valid    = evt.error_code_valid;
        hdr.pending_event_error_code  = evt.error_code;

        vm_vintr_t vi;
        vcpu->ops->get_pending_vintr(vcpu, &vi);
        hdr.pending_vintr         = vi.pending;
        hdr.pending_vintr_vector  = vi.vector;
    }

    /* CPU state outside the VMCB state-save blob (zero-tolerance diff). */
    hdr.int_shadow = vcpu->ops->get_int_shadow(vcpu) ? 1 : 0;
    if (vcpu->ops->sync_dr) vcpu->ops->sync_dr(vcpu);   /* §sync-regs — 그림자를 커널에서 새로 */
    for (int i = 0; i < 4; i++) hdr.dr[i] = vcpu->dr[i];

    hdr.pci_inventory_hash = compute_pci_inventory_hash();
    hdr.disk_topology_hash = compute_disk_topology_hash();
    /* §pool-gen — where each hard disk's write history stood at this save. */
    hdr.disk_gen_magic = SNAPSHOT_DISK_GEN_MAGIC;
    for (UINTN i = 0; i < 8 && i < TOPO_MAX_HDD; i++) {
        UINT32 id, gen;                            /* the header is packed */
        disk_pool_slot_gen(i, &id, &gen);
        hdr.disk_id[i] = id; hdr.disk_gen[i] = gen;
    }
    /* hdr.cpu_feature_hash stays 0 (memset above) — field retained for
     * struct layout stability, no longer a compatibility gate.  The CPU facts
     * worth carrying live in the descriptor below, spelled out rather than
     * hashed: a hash can only say "different", and what a cross-axis load
     * needs to hear is WHICH field and BY HOW MUCH. */
    snapshot_fill_cpu_desc(&hdr);

    /* User-editable display metadata (label / capture-time mode).
     * pending_meta is set by the UI immediately before snapshot_save;
     * the debug F5 path leaves it cleared so old saves keep label="".
     * The chk-cmd debug save bypasses consumption so a UI-staged save
     * isn't silently clobbered if a checkpoint break races in. */
    if (consume_pending && pending_meta.set) {
        snap_memcpy(hdr.label, pending_meta.label, sizeof(hdr.label));
        hdr.mode_kind = pending_meta.mode_kind;
        hdr.mode_bpp  = pending_meta.mode_bpp;
        hdr.mode_w    = pending_meta.mode_w;
        hdr.mode_h    = pending_meta.mode_h;
        pending_meta.set = FALSE;
    }
    hdr.reserved_build_hash = 0;
    hdr.save_anchor_addr = (UINT64)(UINTN)&validate_header;

    /* ---- Write header (placeholder file_size) ---- */
    snap_memset(io_buf, 0, SNAPSHOT_HEADER_SIZE);
    snap_memcpy(io_buf, &hdr, sizeof(hdr));
    st = meta_write(f, io_buf, SNAPSHOT_HEADER_SIZE);
    if (EFI_ERROR(st)) goto fail;

    /* ---- Write hw_state (512 B fixed) ---- */
    snap_memset(io_buf, 0, SNAPSHOT_HW_SIZE);
    vcpu->ops->save_hw_state(vcpu, io_buf);
    st = meta_write(f, io_buf, SNAPSHOT_HW_SIZE);
    if (EFI_ERROR(st)) goto fail;

    /* ---- Write device TLV stream ---- */
    for (snapshot_device_ops_t *ops = device_list_head; ops; ops = ops->next) {
        st = save_one_device(f, ops);
        if (EFI_ERROR(st)) {
            serial_printf("[SNAP] device %a save failed\n", ops->name);
            goto fail;
        }
    }

    /* ---- End-of-stream sentinel (16 zero bytes) ---- */
    snap_memset(io_buf, 0, sizeof(snapshot_tlv_hdr_t));
    st = meta_write(f, io_buf, sizeof(snapshot_tlv_hdr_t));
    if (EFI_ERROR(st)) goto fail;

    /* ---- EPT shadow (extent records, v4) ---- */
    hdr.ept_shadow_offset = meta_tell(f);
    UINT64 t_ept_start = tsc_rdtsc();
    st = save_ept_shadow(f);
    if (EFI_ERROR(st)) goto fail;
    hdr.ept_shadow_size = meta_tell(f) - hdr.ept_shadow_offset;
    UINT64 t_ept_end = tsc_rdtsc();
    if (snapshot_progress_check(f)) { st = EFI_ABORTED; goto fail; }

    /* ---- Guest memory (raw guest_mem_base) ---- */
    hdr.memory_offset = meta_tell(f);
    UINT64 t_mem_start = tsc_rdtsc();
    st = save_memory_stream(f);
    if (EFI_ERROR(st)) goto fail;
    UINT64 t_mem_end = tsc_rdtsc();
    if (snapshot_progress_check(f)) { st = EFI_ABORTED; goto fail; }
    serial_printf("[SNAP] timing: ept=%d ms mem=%d ms\n",
                  (INT64)((tsc_to_us(t_ept_end - t_ept_start) + 500) / 1000),
                  (INT64)((tsc_to_us(t_mem_end - t_mem_start) + 500) / 1000));

    /* ---- Thumbnail section (옵션 — pending_thumb 가 set 일 때만) ---- */
    hdr.thumb_offset = 0;
    hdr.thumb_size   = 0;
    hdr.thumb_w      = 0;
    hdr.thumb_h      = 0;
    if (consume_pending && pending_thumb.set) {
        UINT32 tbytes = pending_thumb.w * pending_thumb.h * 3u;
        hdr.thumb_offset = meta_tell(f);
        hdr.thumb_size   = tbytes;
        hdr.thumb_w      = pending_thumb.w;
        hdr.thumb_h      = pending_thumb.h;
        st = meta_write(f, pending_thumb.buf, tbytes);
        pending_thumb.set = FALSE;
        if (EFI_ERROR(st)) goto fail;
    }

    /* ---- Patch header with final offsets + file_size ---- */
    hdr.file_size = meta_tell(f);
    /* Drop unused tail from prealloc — guest RAM section is RLE-
     * compressed so the actual end is typically far below the
     * prealloc estimate.  Soft-fail OK; only effect is wasted space. */
    (void)meta_truncate(f);
    st = meta_seek(f, 0);
    if (EFI_ERROR(st)) goto fail;
    snap_memset(io_buf, 0, SNAPSHOT_HEADER_SIZE);
    snap_memcpy(io_buf, &hdr, sizeof(hdr));
    st = meta_write(f, io_buf, SNAPSHOT_HEADER_SIZE);
    if (EFI_ERROR(st)) goto fail;

    UINT64 save_dt_us = tsc_to_us(tsc_rdtsc() - save_t0);
    serial_printf("[SNAP] Save complete (%d KB, %d ms)\n",
                  (INT64)((hdr.file_size + 1023U) / 1024U),
                  (INT64)((save_dt_us + 500U) / 1000U));
    hist_ev(HIST_STATE, HIST_ST_SAVE, (UINT32)(hdr.file_size / 1024U), (UINT32)(save_dt_us / 1000U), 0);
    return EFI_SUCCESS;

fail:
    if (st == EFI_ABORTED)
        serial_printf("[SNAP] Save cancelled\n");
    else
        serial_printf("[SNAP] Save FAILED: %x\n", (UINT64)st);
    /* Pending state 도 reset — 다음 save 가 stale meta/thumb 에 영향 안 받게.
     * 단 debug save (consume_pending=FALSE) 는 staging 을 보존. */
    if (consume_pending) {
        pending_meta.set  = FALSE;
        pending_thumb.set = FALSE;
    }
    return st;
}

/* Path wrapper: open the metapartition file, run the core, close it (and
 * unlink the partial file on failure). */
static EFI_STATUS snapshot_save_to_path_inner(const char *path, UINT8 slot_id,
                                             BOOLEAN consume_pending);

/* §quiesce — 교환 이미지는 «기계 하나의 사진» 이어야 한다 (guest/quiesce.h).
 * vCPU 쪽 정지는 지연 op 로 이미 보장되지만, HOST 도메인 워커(audio_tick /
 * present 의 i8042 drain / vga_render)는 게스트 정지 중에도 계속 돌며 게스트
 * 장치 상태를 바꾼다.  여기서 «확인» 을 받는다: 돌아오면 아무 워커도 장치를
 * 만지는 중이 아니고, 풀릴 때까지 아무도 못 들어온다.
 * ★장치별 락으로는 못 얻는 성질이 이것이다 — SB16 과 8237 이 서로 다른 순간에
 * 찍히면 이미지 «안에서» 어긋난다. */
static EFI_STATUS snapshot_save_to_path(const char *path, UINT8 slot_id,
                                        BOOLEAN consume_pending)
{
    guest_quiesce_begin();
    EFI_STATUS st = snapshot_save_to_path_inner(path, slot_id, consume_pending);
    guest_quiesce_end();
    return st;
}

static EFI_STATUS snapshot_save_to_path_inner(const char *path, UINT8 slot_id,
                                             BOOLEAN consume_pending)
{
    if (!meta_is_mounted()) {
        serial_print("[SNAP] Metadata partition not mounted\n");
        return EFI_NOT_READY;
    }
    serial_printf("[SNAP] Save → %a\n", path);
    /* §snap-progress — write <path>.TMP and replace the file only when it is whole: a cancelled
     * or failed overwrite (Quick Save · Save Here) keeps the snapshot that was there. */
    char tmp[SNAPSHOT_PATH_MAX + 8];
    UINTN n = 0;
    for (; path[n] && n < SNAPSHOT_PATH_MAX; n++) tmp[n] = path[n];
    const char *ext = ".TMP";
    while (*ext) tmp[n++] = *ext++;
    tmp[n] = 0;
    meta_mkdir(META_PATH_SNAPSHOT);      /* a machine that came in a package has none if it had no snapshot (2026-12-30) */
    meta_file_t *f = NULL;
    EFI_STATUS st = meta_open(tmp, META_MODE_WRITE, &f);
    if (EFI_ERROR(st)) {
        serial_printf("[SNAP] open failed: %x\n", (UINT64)st);
        return st;
    }
    st = snapshot_write_stream(f, slot_id, consume_pending);
    meta_close(f);
    if (!EFI_ERROR(st)) st = meta_replace(tmp, path);
    if (EFI_ERROR(st)) (void)meta_unlink(tmp);
    return st;
}

/* RAM-backed snapshot: serialize the full VM state into `buf` (byte-identical
 * to the disk snapshot format).  *out_size = bytes written.  For the fast diff
 * loop — no metapartition I/O. */
EFI_STATUS snapshot_save_mem(UINT8 *buf, UINT64 cap, UINT64 *out_size)
{
    meta_file_t *f = NULL;
    EFI_STATUS st = meta_open_mem(buf, cap, META_MODE_WRITE, &f);
    if (EFI_ERROR(st)) return st;
    st = snapshot_write_stream(f, 0xFF, /*consume_pending=*/FALSE);
    if (!EFI_ERROR(st) && out_size) *out_size = meta_size(f);
    meta_close(f);
    return st;
}

EFI_STATUS snapshot_save(UINT8 slot)
{
    if (slot >= SNAPSHOT_MAX_SLOTS)
        return EFI_INVALID_PARAMETER;
    char path[SNAPSHOT_PATH_MAX];
    snapshot_path(path, slot);
    return snapshot_save_to_path(path, slot, /*consume_pending=*/TRUE);
}

EFI_STATUS snapshot_save_debug(void)
{
    /* Reserved debug-only path — not enumerated by the Snapshot UI,
     * doesn't consume a user slot, doesn't touch pending_meta/thumb.
     * slot_id=0xFF marks it as out-of-band in the header. */
    return snapshot_save_to_path(META_PATH_SNAPSHOT "/SNAPDBG.BIN",
                                 0xFF, /*consume_pending=*/FALSE);
}

/* Same, to a caller-chosen META path — lets the freeze bundle write a
 * sequence-numbered snapshot so successive dumps in one session don't overwrite. */
EFI_STATUS snapshot_save_debug_path(const char *path)
{
    return snapshot_save_to_path(path, 0xFF, /*consume_pending=*/FALSE);
}

/* §deferred-snap (snapshot.h) — request from anywhere, save at a safe boundary. */
static volatile BOOLEAN g_snap_req;
static const char      *g_snap_req_why;

void snapshot_request_debug(const char *why)
{
    g_snap_req_why = why ? why : "?";
    g_snap_req     = TRUE;          /* set LAST: the taker reads why only if this is set */
}

BOOLEAN snapshot_pending(void) { return g_snap_req; }   /* §irq-hop — 드라이버가 경계를 C 에 넘겨야 하나 */

BOOLEAN snapshot_take_pending(void)
{
    if (!g_snap_req) return FALSE;
    g_snap_req = FALSE;
    const char *why = g_snap_req_why;
    /* Freeze guest virtual time across the save.  Writing a multi-MB snapshot to
     * the metapartition takes wall-clock the guest must not see as elapsed —
     * otherwise the PIT/RTC backlog dumps into the guest right after the capture
     * and the resumed state carries a tick storm the original never had. */
    tsc_pause_begin();
    EFI_STATUS st = snapshot_save_debug();
    tsc_pause_end();
    serial_printf("[snap-on] %a -> /SNAPSHOT/SNAPDBG.BIN saved=%lx (EFI_STATUS; 0=OK)\n",
                  why, (UINT64)st);
    /* ★The guest keeps running from here, so its DISK keeps moving while this
     * file does not.  If you mean to RESUME from this snapshot, stop the session
     * promptly — a disk that has advanced past the capture point makes the resume
     * diverge in ways that read like a product defect
     * ([[feedback_snapshot_then_quit_immediately]]). */
    /* 게스트는 계속 돈다 — 이 스냅샷에서 RESUME 하려면 세션을 곧 멈춰라(디스크가 캡처
     * 지점을 지나가면 재현이 제품 결함처럼 발산).  캡처 후 즉시 종료는 TRAP=…/snap+exit 로. */
    serial_printf("[snap-on] guest continues — stop the session soon if you will resume from this\n");
    return TRUE;
}

/* ================================================================== */
/* Load                                                                 */
/* ================================================================== */

/* Per-page destination — the mirror of rle_page_src_fn on the save side.
 *
 * ★It has to be a mirror.  Save reads each page through `guest_pages[]` (the
 * EPT view, §mem-image-is-the-guest-view), and load USED TO write the whole
 * image linearly into guest_mem_base.  For every GPA where those two differ —
 * the legacy VGA window, the BIOS shadow, PAM regions — the bytes came out of
 * a device buffer and went back into MAIN DRAM.
 *
 * Mostly that landed in DRAM nobody reads, which is why it survived.  Not at
 * 0xA0000: main DRAM there IS the SMRAM backing, so the image's VGA bytes
 * overwrote the BIOS's SMM handler on every load — including the copy the SMM
 * module had just restored, since the memory section runs AFTER the device
 * stream (load_device_stream → load_ept_shadow → load_memory_stream).
 * Measured 2026-08-18: with the SMM payload carrying SMRAM correctly, a resume
 * still died `#UD @ a000:ff70` on the first SMI — the module restored it and
 * the memory section wiped it 20 lines later.
 *
 * Writing each page back where it was read from is idempotent for the other
 * aliased windows (VGA/i440fx modules restored those same bytes from their own
 * payloads moments earlier) and leaves main DRAM under them untouched. */
typedef UINT8 *(*rle_page_dst_fn)(const void *ctx, UINT64 idx);

static UINT8 *rle_dst_linear(const void *ctx, UINT64 idx)
{
    return (UINT8 *)ctx + idx * GUEST_PAGE_SIZE;
}

static UINT8 *guest_page_dst(const void *ctx, UINT64 idx)
{
    (void)ctx;
    UINT8 *hpa = (UINT8 *)(UINTN)guest_pages[idx];
    return hpa ? hpa : ((UINT8 *)guest_mem_base + idx * GUEST_PAGE_SIZE);
}

static EFI_STATUS load_pages_rle_core(meta_file_t *f, UINT64 total_pages,
                                      rle_page_dst_fn dst_of, const void *ctx)
{
    UINT64 idx = 0;
    while (idx < total_pages) {
        UINT32 hdr[2];
        UINTN got = 0;
        EFI_STATUS st = meta_read(f, hdr, sizeof(hdr), &got);
        if (EFI_ERROR(st)) return st;
        if (got != sizeof(hdr)) return EFI_END_OF_FILE;

        UINT64 z = hdr[0], d = hdr[1];
        if (z == 0 && d == 0) {
            serial_print("[SNAP] page RLE: empty record\n");
            return EFI_COMPROMISED_DATA;
        }
        if (idx + z + d > total_pages) {
            serial_printf("[SNAP] page RLE overflow: idx %d + z %d + d %d > total %d\n",
                          (INT64)idx, (INT64)z, (INT64)d, (INT64)total_pages);
            return EFI_COMPROMISED_DATA;
        }

        /* ★Page at a time — destinations are not contiguous once dst_of()
         * follows the EPT view, so a single memset/read across a run would
         * spill from one backing buffer into the next. */
        for (UINT64 k = 0; k < z; k++)
            snap_memset(dst_of(ctx, idx + k), 0, GUEST_PAGE_SIZE);
        for (UINT64 k = 0; k < d; k++) {
            UINT8 *p = dst_of(ctx, idx + z + k);
            st = meta_read(f, p, GUEST_PAGE_SIZE, &got);
            if (EFI_ERROR(st)) return st;
            if (got != GUEST_PAGE_SIZE) return EFI_END_OF_FILE;
            /* Progress callback — Save 와 동일 패턴. */
            if (((k + 1) * GUEST_PAGE_SIZE) % MEM_CHUNK_BYTES == 0 &&
                snapshot_progress_check(f)) return EFI_ABORTED;
        }
        idx += z + d;
        if (d == 0 && snapshot_progress_check(f)) return EFI_ABORTED;
    }
    return EFI_SUCCESS;
}

EFI_STATUS snapshot_load_pages_rle(meta_file_t *f, UINT8 *dst,
                                   UINT64 total_bytes)
{
    if ((total_bytes & (GUEST_PAGE_SIZE - 1)) != 0)
        return EFI_INVALID_PARAMETER;
    return load_pages_rle_core(f, total_bytes / GUEST_PAGE_SIZE,
                               rle_dst_linear, dst);
}

/* ★The guest memory image goes back through the SAME per-page mapping the
 * save read it through — see rle_page_dst_fn above for what the old linear
 * write cost.  load_ept_shadow() has already run at this point, so
 * guest_pages[] is the restored mapping, not this boot's leftovers. */
static EFI_STATUS load_memory_stream(meta_file_t *f)
{
    return load_pages_rle_core(f, g_guest_ram_size / GUEST_PAGE_SIZE,
                               guest_page_dst, NULL);
}

/* Skip `bytes` of payload via chunked dummy reads.  Used when the saved
 * file contains a device unknown to this build (forward compat). */
static EFI_STATUS skip_payload(meta_file_t *f, UINT32 bytes)
{
    while (bytes) {
        UINT32 n = (bytes > sizeof(io_buf)) ? (UINT32)sizeof(io_buf) : bytes;
        UINTN got = 0;
        EFI_STATUS st = meta_read(f, io_buf, n, &got);
        if (EFI_ERROR(st)) return st;
        if (got != n) return EFI_END_OF_FILE;
        bytes -= n;
    }
    return EFI_SUCCESS;
}

/* Cross-axis loads (86Box → us) skip a module whose exchange-layout version
 * this build cannot interpret instead of failing the whole file, and print a
 * roll-up at the end.  Rationale — the two axes are independent
 * implementations, so one module WILL lag the other; refusing 16 good modules
 * because one is a revision behind makes the vehicle useless.  The engine
 * already treats an UNKNOWN module exactly this way (skip + log), and "I
 * cannot interpret this payload" is the same situation.
 *
 * ★Same-axis loads keep the hard reject.  There the mismatch means a stale
 *   file against this build, and a partially-applied machine is strictly worse
 *   than a refusal.  Do NOT relax that — the loud skip is honest only because
 *   the caller of a cross-load already knows it is assembling a chimera
 *   (DESIGN-86BOX-SNAPSHOT D5).  */
static EFI_STATUS load_device_stream(meta_file_t *f, BOOLEAN foreign)
{
    UINT32 skipped = 0;

    for (;;) {
        snapshot_tlv_hdr_t th;
        UINTN got = 0;
        EFI_STATUS st = meta_read(f, &th, sizeof(th), &got);
        if (EFI_ERROR(st)) return st;
        if (got != sizeof(th)) return EFI_END_OF_FILE;

        if (th.magic == 0 && th.size == 0) {
            if (skipped)
                serial_printf("[SNAP] ★ %a: %d module(s) skipped — those devices "
                              "keep the state of the machine that was already "
                              "running (D5: 이건 chimera 다)\n",
                              foreign ? "cross-axis load" : "load",
                              (INT64)skipped);
            return EFI_SUCCESS;  /* sentinel */
        }

        char nm[5] = {
            (char)(th.magic), (char)(th.magic >> 8),
            (char)(th.magic >> 16), (char)(th.magic >> 24), 0
        };

        snapshot_device_ops_t *ops = find_device(th.magic);
        if (!ops) {
            serial_printf("[SNAP] Unknown device '%a' in saved file — skipped\n", nm);
            st = skip_payload(f, th.size);
            if (EFI_ERROR(st)) return st;
            skipped++;
            continue;
        }
        if (ops->version != th.version) {
            serial_printf("[SNAP] %a version %d (want %d)\n",
                          ops->name, (INT64)th.version, (INT64)ops->version);
            if (!foreign)
                return EFI_INCOMPATIBLE_VERSION;
            serial_printf("[SNAP] ★ '%a' 교환 레이아웃이 축마다 다른 판 — 이 모듈만 "
                          "건너뛴다\n", nm);
            st = skip_payload(f, th.size);
            if (EFI_ERROR(st)) return st;
            skipped++;
            continue;
        }
        /* Generic config guard: reject if a device's fingerprint (a hash of
         * fixed config the load does NOT restore — I/O base, IRQ) differs.
         * Enforced ONLY when the device currently declares a fingerprint.  A
         * device with none (the common case) does not gate — and critically,
         * a device that DROPPED its fingerprint (ne2k removed its host-MAC
         * misuse) must IGNORE the stale non-zero value still baked into older
         * save files, rather than reject against current==0.  No device sets
         * one today; the hook remains for a device with genuinely fixed config. */
        if (ops->fingerprint) {
            UINT32 cur_fp = ops->fingerprint();
            if (cur_fp != th.fingerprint) {
                serial_printf("[SNAP] %a fingerprint mismatch %x→%x\n",
                              ops->name, (UINT64)th.fingerprint, (UINT64)cur_fp);
                return EFI_INCOMPATIBLE_VERSION;
            }
        }

        /* Streaming variant — module reads directly via meta_read. */
        if (ops->load_stream) {
            st = ops->load_stream(f, th.size);
            if (EFI_ERROR(st)) {
                serial_printf("[SNAP] %a load_stream failed: %x\n",
                              ops->name, (UINT64)st);
                return st;
            }
            continue;
        }

        /* Buffered variant — must fit in workbuf. */
        if (th.size > sizeof(io_buf)) {
            serial_printf("[SNAP] %a payload %d > workbuf %d\n",
                          ops->name, (INT64)th.size, (INT64)sizeof(io_buf));
            return EFI_COMPROMISED_DATA;
        }
        st = meta_read(f, io_buf, th.size, &got);
        if (EFI_ERROR(st)) return st;
        if (got != th.size) return EFI_END_OF_FILE;
        if (ops->load) {
            st = ops->load(io_buf, th.size);
            if (EFI_ERROR(st)) {
                serial_printf("[SNAP] %a load failed: %x\n",
                              ops->name, (UINT64)st);
                return st;
            }
        }
    }
}

/* Core deserializer: read the full snapshot stream from an already-open
 * meta_file (FAT- or RAM-backed) and apply it to the live VM.  Does NOT
 * close f (caller closes). */
/* Staging for the resume-time key-release replay — see its use below. */
#define SNAP_RELAY_MAX 64
static UINT8 g_relay[SNAP_RELAY_MAX];
static UINTN g_relay_n;
static void relay_collect(UINT8 sc)
{
    if (g_relay_n < SNAP_RELAY_MAX) g_relay[g_relay_n++] = sc;
}

/* §pool-gen — the disk guard.  TRUE = refused (why = the first disk that blocks it).
 * Off for a cross-axis file (another backend wrote it — its disks are its own). */
static char    g_guard_why[320];
static BOOLEAN g_guard_force;

static BOOLEAN disk_guard(const snapshot_header_v2_t *h, char *why, UINTN cap)
{
    if (why && cap) why[0] = 0;
    if (h->disk_gen_magic != SNAPSHOT_DISK_GEN_MAGIC || snapshot_header_is_foreign(h)) return FALSE;
    for (UINTN i = 0; i < 8 && i < TOPO_MAX_HDD; i++)
        if (disk_pool_check(i, h->disk_id[i], h->disk_gen[i], why, cap)) return TRUE;
    return FALSE;
}

void snapshot_force_disk_guard_once(void) { g_guard_force = TRUE; }
const char *snapshot_disk_guard_why(void) { return g_guard_why; }

BOOLEAN snapshot_disk_guard_slot(UINT8 slot, char *why, UINTN cap)
{
    if (why && cap) why[0] = 0;
    if (slot >= SNAPSHOT_MAX_SLOTS || !meta_is_mounted()) return FALSE;
    char path[SNAPSHOT_PATH_MAX];
    snapshot_path(path, slot);
    meta_file_t *f = NULL;
    if (EFI_ERROR(meta_open(path, META_MODE_READ, &f))) return FALSE;
    snapshot_header_v2_t hdr;
    UINTN n = 0;
    EFI_STATUS st = meta_read(f, &hdr, sizeof hdr, &n);
    meta_close(f);
    if (EFI_ERROR(st) || n != sizeof hdr || hdr.magic != SNAPSHOT_FILE_MAGIC) return FALSE;
    return disk_guard(&hdr, why, cap);
}

static EFI_STATUS snapshot_read_stream(meta_file_t *f, UINT8 expect_slot)
{
    EFI_STATUS st;

    /* ---- Header ---- */
    snapshot_header_v2_t hdr;
    UINTN got = 0;
    st = meta_read(f, io_buf, SNAPSHOT_HEADER_SIZE, &got);
    if (EFI_ERROR(st) || got != SNAPSHOT_HEADER_SIZE) {
        st = EFI_ERROR(st) ? st : EFI_END_OF_FILE;
        goto fail;
    }
    snap_memcpy(&hdr, io_buf, sizeof(hdr));

    st = validate_header(&hdr, expect_slot);
    if (EFI_ERROR(st)) goto fail;

    /* §pool-gen — another machine / program wrote a disk after this save.  Refused
     * unless the user asked for it anyway (snapshot_force_disk_guard_once). */
    {
        BOOLEAN force = g_guard_force;
        g_guard_force = FALSE;
        if (disk_guard(&hdr, g_guard_why, sizeof g_guard_why)) {
            if (!force) {
                serial_printf("[SNAP] Reject (disk guard): %a\n", g_guard_why);
                st = EFI_SECURITY_VIOLATION;
                goto fail;
            }
            serial_printf("[SNAP] ★disk guard overridden by the user: %a\n", g_guard_why);
        }
    }

    /* Cross-boot is handled correctly by the v4 ept_shadow extent
     * record format + page-source registry — saved (kind, offset)
     * resolves to the new boot's HPA via each device's re-registration.
     * The save_anchor_addr field is retained for diagnostic logging
     * only; mismatch no longer triggers reject. */
    {
        UINT64 cur_anchor = (UINT64)(UINTN)&validate_header;
        if (hdr.save_anchor_addr && hdr.save_anchor_addr != cur_anchor) {
            serial_printf(
                "[SNAP] cross-boot load: save anchor=%lx cur=%lx "
                "(rebind via page-source registry)\n",
                hdr.save_anchor_addr, cur_anchor);
        }
    }

    /* ---- Guest-visible CPU descriptor ----
     * Reported BEFORE any state is applied, so the warning is on screen ahead
     * of whatever the divergence goes on to cause.  Never rejects. */
    (void)snapshot_warn_cpu_desc(&hdr);

    /* ---- HW state ---- */
    st = meta_read(f, io_buf, SNAPSHOT_HW_SIZE, &got);
    if (EFI_ERROR(st) || got != SNAPSHOT_HW_SIZE) {
        st = EFI_ERROR(st) ? st : EFI_END_OF_FILE;
        goto fail;
    }
    vcpu->ops->load_hw_state(vcpu, io_buf);

    /* ---- Device TLV stream ---- */
    {   extern void cirrus_shadow_drop(void); cirrus_shadow_drop(); }   /* §cl-shadow — VRAM 이 새로 온다: 옛 그림자를 내보내지 않는다 */
    st = load_device_stream(f, snapshot_header_is_foreign(&hdr));
    if (EFI_ERROR(st)) goto fail;

    /* ---- EPT/NPT shadow (force-correct any divergence between the
     *      modules' replayed state and the saved EPT mapping) ---- */
    st = meta_seek(f, hdr.ept_shadow_offset);
    if (EFI_ERROR(st)) goto fail;
    st = load_ept_shadow(f);
    if (EFI_ERROR(st)) goto fail;

    /* ---- Reconstruct the VBE LFB mapping (host-side, not in any TLV) ----
     * The 8MB LFB is mapped as a dedicated relocatable KVM slot + an
     * JIT guest_himap range (vbe_lfb_reeval, DESIGN-VBE-LFB.md),
     * both ABOVE the managed RAM window — so the ept_shadow above (which
     * only covers 0..g_guest_num_pages) does NOT carry them, and a fresh
     * VMM starts with the slot torn down.  Re-derive it now that BOTH the
     * VGA state (vs.vbe.lfb_enabled) and the PCI config (BAR0/COMMAND) are
     * restored — order-independent of the device TLV stream, and the exact
     * analogue of pci_emu_snap_load's option-ROM re-notify.  reeval also
     * tears the slot DOWN when loading a non-LFB snapshot over a live LFB
     * session, reconciling stale host-side state either way. */
    vbe_lfb_reeval();
    /* §dual-head — the second card's LFB, likewise.  Its BAR is the one Windows
     * gave it (the BIOS leaves the card off), so a fresh VMM has nothing mapped
     * there until this runs (DESIGN-DUAL-HEAD §5). */
    if (vga_card_dual()) c1_vbe_lfb_reeval();

    /* ---- Guest memory (raw guest_mem_base dump) ---- */
    st = meta_seek(f, hdr.memory_offset);
    if (EFI_ERROR(st)) goto fail;
    st = load_memory_stream(f);
    if (EFI_ERROR(st)) goto fail;

    /* Pay back the releases the SAVING host still owed its guest.
     *
     * A snapshot taken while a host UI held the machine froze a guest that was
     * mid-keystroke: the user's hotkey was down, and the physical release landed
     * after this file was written.  The saving host recorded exactly which keys
     * that was (kbd_dev's pending-release set, its own snapshot module), so the
     * loading host just emits them — no guessing.
     *
     * ★This used to re-derive the set from the GUEST, by reading BDA 0040:0017.
     * That is guest RAM at a fixed address: meaningful only while a BIOS owns
     * the keyboard, silently wrong otherwise, and it could not distinguish "the
     * host owes a release" from "the guest genuinely has a key down".  It is
     * gone.  Old assets carry no kbdrel module, so the set loads empty and they
     * behave exactly as they did — see kbd_dev.c on why a NEW module rather than
     * a field added to an existing one.
     *
     * Queue only; the pacer clocks them out one per handler frame (0xAD window +
     * PS/2 wire time — see i8042_pump_one).  Runs here, after the whole device
     * stream, so it lands on top of the restored i8042 queue rather than under
     * it. */
    if (kbd_dev_guest_holds_any()) {
        /* Collect first, then insert at the FRONT of the restored queue: these
         * releases describe the machine BEFORE whatever else is already queued,
         * so they must reach the guest first.  Appending let a `keysnap`-baked
         * ENTER be consumed while the modifier was still phantom-held, arriving
         * as Ctrl+ENTER and being discarded (measured 2026-08-12).
         * (kbd_dev's sink is a context-free function pointer, hence the file
         * static rather than a closure.) */
        g_relay_n = 0;
        kbd_dev_emit_guest_held_breaks(relay_collect);
        i8042_replay_release_batch(g_relay, g_relay_n);
        serial_print("[snap] resume: released the keys the saved guest believed held\n");
    }

    /* Live-window refresh + decode-cache flush, placed AFTER the RAM
     * stream (the flush must cover the rewritten pages) and BEFORE the
     * accessor-routed GPR restore below — sync_in copies the (pre-load)
     * v->gprs into the jit file, so doing it later would overwrite
     * the freshly restored GPRs with stale values.  The load_hw_state
     * wrapper's own sync_in ran too early for both (RAM not yet
     * loaded), so this ordering is load-bearing.  No-op without a live
     * window. */
    jit_snapshot_sync_in(vcpu);

    /* ---- Restore GPRs and control fields from header ----
     * Accessor-routed for the six software GPRs (active backend's file,
     * §2.7 (B)); R8-R15 raw — see the save-side comment. */
    guest_gprs_t *gprs = &vcpu->gprs;
    vcpu_set_gpr(vcpu, VM_GPR_RBX, hdr.rbx); vcpu_set_gpr(vcpu, VM_GPR_RCX, hdr.rcx);
    vcpu_set_gpr(vcpu, VM_GPR_RDX, hdr.rdx); vcpu_set_gpr(vcpu, VM_GPR_RSI, hdr.rsi);
    vcpu_set_gpr(vcpu, VM_GPR_RDI, hdr.rdi); vcpu_set_gpr(vcpu, VM_GPR_RBP, hdr.rbp);
    gprs->r8  = hdr.r8;  gprs->r9  = hdr.r9;
    gprs->r10 = hdr.r10; gprs->r11 = hdr.r11;
    gprs->r12 = hdr.r12; gprs->r13 = hdr.r13;
    gprs->r14 = hdr.r14; gprs->r15 = hdr.r15;
    {
        vm_event_t evt = {
            .valid            = hdr.pending_event_valid,
            .vector           = hdr.pending_event_vector,
            .kind             = hdr.pending_event_kind,
            .error_code_valid = hdr.pending_event_ec_valid,
            .error_code       = hdr.pending_event_error_code,
        };
        vcpu->ops->set_event(vcpu, &evt);

        vm_vintr_t vi = {
            .pending = hdr.pending_vintr,
            .vector  = hdr.pending_vintr_vector,
        };
        vcpu->ops->set_pending_vintr(vcpu, &vi);
    }

    /* CPU state outside the VMCB state-save blob (zero-tolerance diff). */
    vcpu->ops->set_int_shadow(vcpu, hdr.int_shadow != 0);
    for (int i = 0; i < 4; i++) vcpu->dr[i] = hdr.dr[i];
    /* (No trailing sync_in here: the GPR restore above is accessor-routed
     * into the active backend's file, and event/vintr state lives in the
     * VMCB, which the JIT reads at its own boundaries.  The
     * live-window refresh happened right after the memory stream — a
     * later sync_in would clobber the restored GPRs with the stale
     * v->gprs container.) */

    /* §legacy-window 게이트 — 로드가 끝난 시점의 0xA0000-0xBFFFF 라우팅을 한 줄로.
     *
     * 이 창의 페이지는 둘 중 하나여야 한다: perm 에 W 가 있어 «직결 RAM» 이거나,
     * 그 GPA 를 덮는 MMIO 리전이 있거나.  둘 다 아니면 게스트 쓰기는
     * mmio_is_mmio() 를 «아니오» 로 통과해 mem_write8() 로 내려가고, 카드 뒤편의
     * 선형 별칭(vs.memory + gpa-0xA0000)에 조용히 쌓인다.  플레인 인터리브 렌더러는
     * 거기를 읽지 않으므로 **화면은 로드 당시로 굳고 게스트는 멀쩡히 돈다** — 장치
     * 결함과 구별되지 않는 증상이다 (DESIGN-86BOX-SNAPSHOT D13: S3 의 B 창이
     * 이렇게 주인을 잃는다).
     *
     * 장치 load_stream 이 아니라 여기서 재는 이유: EPT extent 적용도, 다른 모듈의
     * 리전 재유도도 장치 스트림 «뒤» 라 그 앞에서 재면 옳게 보인다.  스냅샷
     * 페이로드에는 이 사실이 없으므로 왕복 게이트는 원리적으로 못 본다. */
    {
        UINT64 hole_gpa = 0;
        UINT32 holes    = 0;
        for (UINT64 g = 0xA0000; g < 0xC0000; g += GUEST_PAGE_SIZE) {
            UINTN pn  = (UINTN)(g >> GUEST_PAGE_SHIFT);
            UINT8 pm  = (pn < g_guest_num_pages && guest_pages_perm)
                      ? guest_pages_perm[pn] : 0;
            if ((pm & GUEST_PERM_W) || mmio_region_index(g) >= 0) continue;
            if (holes++ == 0) hole_gpa = g;
        }
        serial_printf("[SNAP] legacy-window: a0000=r%d b0000=r%d b8000=r%d holes=%d\n",
                      (INT64)mmio_region_index(0xA0000),
                      (INT64)mmio_region_index(0xB0000),
                      (INT64)mmio_region_index(0xB8000), (INT64)holes);
        if (holes)
            serial_printf("[SNAP] ★ legacy window %x: perm 에 W 도 없고 MMIO 리전도 "
                          "없다 — 게스트 쓰기가 카드 뒤 선형 별칭으로 샌다\n",
                          hole_gpa);
    }

    usb_ports_after_load();      /* §usb-live — what is on the USB ports now against what the saved guest had there */

    g_load_occurred = TRUE;
    serial_print("[SNAP] Load complete\n");
    hist_ev(HIST_STATE, HIST_ST_LOAD, 0, 0, 0);
    return EFI_SUCCESS;

fail:
    serial_printf("[SNAP] Load FAILED: %x\n", (UINT64)st);
    return st;
}

/* Path wrapper: open the metapartition file, run the core, close it. */
static EFI_STATUS snapshot_load_from_path_inner(const char *path, UINT8 expect_slot,
                                                const UINT8 *buf, UINT64 size);

/* §quiesce — 저장과 같은 이유.  로드는 더 날카롭다: 워커가 «복원 중인» 장치를
 * 만지면 절반만 복원된 상태 위에 옛 값이 덮인다. */
/* §load-cancel — phase 1: the whole file into memory, with progress and Esc.  Nothing of the
 * machine changes here, so a cancel is clean.  NULL + EFI_SUCCESS = no memory for it (the
 * caller streams instead, without a cancel). */
static EFI_STATUS read_whole_file(const char *path, UINT8 **out, UINT64 *out_size)
{
    *out = NULL; *out_size = 0;
    if (!meta_is_mounted()) return EFI_NOT_READY;
    meta_file_t *f = NULL;
    EFI_STATUS st = meta_open(path, META_MODE_READ, &f);
    if (st == EFI_NOT_FOUND) { serial_printf("[SNAP] %a not found\n", path); return st; }
    if (EFI_ERROR(st)) { serial_printf("[SNAP] open failed: %x\n", (UINT64)st); return st; }
    UINT64 size = meta_size(f);
    UINT8 *buf = size ? malloc(size) : NULL;
    if (!buf) {
        serial_printf("[SNAP] no %d MB to read %a first — loading it straight (no cancel)\n",
                      (INT64)(size >> 20), path);
        meta_close(f);
        return EFI_SUCCESS;
    }
    UINT64 pos = 0;
    while (pos < size) {
        UINTN want = (UINTN)((size - pos) > (1U << 20) ? (1U << 20) : (size - pos)), got = 0;
        st = meta_read(f, buf + pos, want, &got);
        if (!EFI_ERROR(st) && got != want) st = EFI_END_OF_FILE;
        if (EFI_ERROR(st)) break;
        pos += got;
        if (snapshot_progress_check(f)) { st = EFI_ABORTED; break; }
    }
    meta_close(f);
    if (EFI_ERROR(st)) {
        free(buf);
        if (st == EFI_ABORTED) serial_printf("[SNAP] Load cancelled (nothing changed)\n");
        return st;
    }
    *out = buf; *out_size = size;
    return EFI_SUCCESS;
}

static EFI_STATUS snapshot_load_from_path(const char *path, UINT8 expect_slot)
{
    UINT8 *buf = NULL; UINT64 size = 0;
    EFI_STATUS st = read_whole_file(path, &buf, &size);
    if (EFI_ERROR(st)) return st;

    /* §vidcap — G goes back: the recording ends here (DESIGN-VIDEO-CAPTURE §7).  The encoder
     * drains on its own thread; the UI shows «Snapshot loaded - Saved: …». */
    { extern BOOLEAN vidcap_request_stop(const char *reason); vidcap_request_stop("Snapshot loaded"); }
    g_prog_no_cancel = TRUE;                    /* from here the machine is being replaced */
    guest_quiesce_begin();
    st = snapshot_load_from_path_inner(path, expect_slot, buf, size);
    guest_quiesce_end();
    g_prog_no_cancel = FALSE;
    free(buf);
    return st;
}

/* ================================================================== */
/* §postload-digest — 「같은 슬롯인데 부팅 로드는 되고 중간 로드는 깨진다」    */
/*                                                                     */
/* 두 경우의 차이는 정의상 스냅샷 «밖» 에 있다.  이미 그런 것이 셋 알려져       */
/* 있고(JIT 블록캐시·TLB·디코드 캐시, 바로 아래 flush), 그것들은 로드가        */
/* 비운다.  이 다이제스트는 «장치 상태에도 그런 게 남는가» 를 갈라낸다 —       */
/* 로드 직후 각 장치를 그 장치 자신의 save 로 뽑아 해시한다.                  */
/*                                                                     */
/* 판정: 같은 슬롯을 부팅 로드한 런과 중간 로드한 런의 줄이 «전부 같아야»       */
/* 한다.  다른 줄이 있으면 그 장치가 직전 기계의 값을 이어받은 것이고,         */
/* 전부 같으면 범인은 장치 모듈 밖(호스트측 타이머·오디오·엔진)이다.           */
/* SNAP_LOAD_AUDIT=2 (§load-audit)                                     */
/* ================================================================== */
static void postload_digest(int lvl)
{
    for (snapshot_device_ops_t *ops = device_list_head; ops; ops = ops->next) {
        UINT32 sz = ops->size ? ops->size() : 0;
        if (!ops->save || sz == 0) {
            /* 스트리밍 모듈(VGA VRAM·메모리)은 버퍼 경로가 없다 — 건너뛴 것을
             * 침묵시키지 않는다.  「안 찍힌 장치」가 용의선상에서 빠진 줄 알면
             * 안 되니까. */
            serial_printf("[postload] %a  (버퍼 save 없음 — 대조 불가)\n",
                          ops->name);
            continue;
        }
        if (sz > sizeof(io_buf)) {
            serial_printf("[postload] %a  (%d B > workbuf — 대조 불가)\n",
                          ops->name, (INT64)sz);
            continue;
        }
        for (UINT32 i = 0; i < sz; i++) io_buf[i] = 0;
        ops->save(io_buf);
        UINT32 h = 2166136261u;
        for (UINT32 i = 0; i < sz; i++) { h ^= io_buf[i]; h *= 16777619u; }
        serial_printf("[postload] %a %x (%d B)\n", ops->name, (UINT64)h, (INT64)sz);
        /* SNAP_LOAD_AUDIT=3 — 작은 모듈은 값까지.  해시는 «다르다» 만 말하고
         * 그 다름이 결함인지 시간 위상인지는 못 가른다(pit 는 라이브 TSC 위상을
         * 싣는다).  대조에 쓰려면 필드를 봐야 한다. */
        if (lvl >= 3 && sz <= 1024) {
            static char hex[1024 * 3 + 1];
            static const char *H = "0123456789abcdef";
            UINT32 n = 0;
            for (UINT32 i = 0; i < sz; i++) {
                hex[n++] = H[io_buf[i] >> 4];
                hex[n++] = H[io_buf[i] & 15];
                hex[n++] = ' ';
            }
            hex[n] = 0;
            serial_printf("[postload]   %a = %a\n", ops->name, hex);
        }
    }

    /* ★장치 TLV 가 전부 같아도 «기계가 같다» 가 아니다 — 게스트 RAM 은 이 모듈
     * 목록에 없다.  로드가 실어야 할 것 중 가장 큰 덩어리를 빼놓고 「전부 동일」
     * 이라고 말하면, 그게 바로 침묵하는 갭이다.  저 아래 1 MB 는 실모드 게스트의
     * 코드·데이터·DMA 링이 전부 사는 곳이라 이 버그에는 그것으로 충분하다. */
    {
        /* ★대역으로 나눠 찍는다 — 한 덩어리 해시는 «다르다» 만 말하고 어디가 다른지
         * 못 말한다.  그리고 1 MB 까지만 재고 「메모리는 동일」이라고 부르지 마라:
         * 실모드 데모라도 확장 메모리에 자기 데이터를 둘 수 있다. */
        static const UINT32 band[] = { 0x100000u, 0x1000000u, 0x4000000u, 0x8000000u };
        UINT32 lo = 0;
        for (UINTN b = 0; b < sizeof(band) / sizeof(band[0]); b++) {
            UINT32 h = 2166136261u;
            for (UINT32 a = lo; a < band[b]; a++) { h ^= mem_read8(a); h *= 16777619u; }
            serial_printf("[postload] RAM %x..%x %x\n",
                          (UINT64)lo, (UINT64)band[b], (UINT64)h);
            lo = band[b];
        }
    }
}

/* ================================================================== */
/* §load-audit — 「로드가 무엇을 남겼나」.  SNAP_LOAD_AUDIT=<레벨>          */
/*                                                                     */
/* 로드는 장치 상태를 갈아끼우면서 포트 매핑과 호스트 타이머 등록도 다시   */
/* 놓는데, 그 재배치가 남긴 흠은 어떤 장치 상태에도 흔적이 없다(92f4dbd4 —   */
/* 주소 0 으로 실린 LPT 슬롯이 8237 포트를 지웠다).                         */
/*   1  호스트측 — 한 판으로 판정한다(가볍다)                               */
/*      [port-diff]     로드 전/후 64K 포트 소유 지도 + 잃은 포트를 지운 곳 */
/*      [timer-census]  로드 직후 활성 타이머 엔트리 — 해제 없는 재등록은   */
/*                      발화율로는 안 보인다(IRQ 마스크·IRR 병합에 묻힌다)  */
/*   2  + 장치측 [postload] 장치별·RAM 대역 해시 — 두 판(부팅 로드 / 중간   */
/*      로드)의 로그를 diff 한다.  RAM 을 바이트로 훑어 로드가 느려진다.     */
/*   3  + 1 KB 이하 장치는 바이트 값까지                                    */
/* ================================================================== */
static int snap_load_audit_level(void)
{
    static int lvl = -1;
    if (lvl < 0) { const char *e = getenv("SNAP_LOAD_AUDIT"); lvl = (e && *e) ? (int)strtol(e, NULL, 0) : 0; }
    return lvl;
}

static EFI_STATUS snapshot_load_from_path_inner(const char *path, UINT8 expect_slot,
                                                const UINT8 *buf, UINT64 size)
{
    if (!buf && !meta_is_mounted()) {
        serial_print("[SNAP] Metadata partition not mounted\n");
        return EFI_NOT_READY;
    }
    meta_file_t *f = NULL;
    EFI_STATUS st = buf ? meta_open_mem((void *)buf, size, META_MODE_READ, &f)
                        : meta_open(path, META_MODE_READ, &f);
    if (st == EFI_NOT_FOUND) {
        serial_printf("[SNAP] %a not found\n", path);
        return EFI_NOT_FOUND;
    }
    if (EFI_ERROR(st)) {
        serial_printf("[SNAP] open failed: %x\n", (UINT64)st);
        return st;
    }
    serial_printf("[SNAP] Load ← %a\n", path);
    if (snap_load_audit_level() >= 1) {   /* §load-audit — 로드 «전» 의 포트 지도 */
        extern void ioport_owner_snapshot(void);
        ioport_owner_snapshot();
    }
    st = snapshot_read_stream(f, expect_slot);
    meta_close(f);

    /* ★A load replaces guest RAM wholesale, so every translation the JIT and the
     * decode cache are holding describes bytes that no longer exist.  Without
     * this the resumed guest executes STALE translations of the pre-load memory
     * and immediately runs off the rails.
     *
     * Measured on the reported repro (loading a Second Reality snapshot into a
     * booted DOS session): a #UD storm at 3a00:f3e, where the restored memory
     * actually holds `81 C7 04 00 / 66 26 89 05` — add di,4 ; mov dword ES:[di],eax,
     * an unrolled 32-bit framebuffer store loop.  Valid code, decoded as garbage
     * because the cached block came from whatever DOS had at that address.
     *
     * ★This is exactly why the SAME snapshot resumes perfectly through the boot
     * auto-load path: there the guest has never executed, so the cache is empty.
     * The bug needed a warm cache, which is why it looked like the snapshot was
     * at fault.  (The 86Box design note already flagged the mirror-image concern
     * for its dynarec block cache — same hazard, other axis.) */
    if (!EFI_ERROR(st)) {
        hyb_post_end("스냅샷 로드");      /* §post-jit — the guest is past that POST */
        jit_flush_all();
        /* ★Same hazard, second cache.  The TLB caches guest linear->physical
         * translations, whose entire basis — CR0.PG, CR3 and the page tables in
         * guest RAM — a load replaces.  A guest MOV to CR3 (or toggling PG)
         * flushes the TLB as a side effect (handlers.c:2391/2404/2406); a load
         * assigns that state DIRECTLY and so never triggers it, leaving entries
         * that map to the previous guest's physical pages.
         *
         * Every cache keyed on guest memory or guest paging has to be dropped
         * here for the same reason, which is why both calls live at this one
         * point rather than being sprinkled through the section loaders. */
        tlb_flush_all();
        /* ★And the decode cache, which jit_flush_all does NOT cover — it drops
         * the block/step caches only.  dcache holds DECODED instructions keyed
         * by address, so it goes stale for exactly the same reason.  The guest's
         * own invalidating path already treats the three as one group
         * (handlers.c pairs dcache_flush + tlb_flush_all); a load has to do the
         * same, and for a stronger reason: it changes more memory at once than
         * any guest instruction can. */
        dcache_flush();
        int audit = snap_load_audit_level();   /* §load-audit */
        if (audit >= 1) {
            extern void ioport_owner_diff(const char *);
            extern void timer_census(const char *);
            ioport_owner_diff("load");
            timer_census("postload");
        }
        if (audit >= 2)
            postload_digest(audit);
    }

    return st;
}

/* RAM-backed load: restore VM state from a buffer produced by
 * snapshot_save_mem (byte-identical format). */
EFI_STATUS snapshot_load_mem(const UINT8 *buf, UINT64 size)
{
    meta_file_t *f = NULL;
    EFI_STATUS st = meta_open_mem((void *)buf, size, META_MODE_READ, &f);
    if (EFI_ERROR(st)) return st;
    st = snapshot_read_stream(f, SNAPSHOT_EXPECT_SLOT_ANY);
    meta_close(f);
    return st;
}

#if DEBUG_MODE >= 1
/* ---- Full-snapshot byte comparator (zero-tolerance diff oracle core) ---- *
 * Compare two mem-snapshots (snapshot_save_mem output), masking the values that
 * legitimately differ between two saves and are not guest-execution state: the
 * volatile header metadata (timestamp_tsc / save_wall_seconds / saved_time_str)
 * and the CMOS live wall clock (snap_cmos_wall_range — see there).  Reports the
 * first differing byte: absolute offset, section, and (header/hw_state) field.
 * The comparison coverage == the snapshot's field coverage (audited in (B)). */

static BOOLEAN snap_off_is_volatile(UINT64 off)
{
    UINT64 ts = __builtin_offsetof(snapshot_header_v2_t, timestamp_tsc);
    UINT64 ws = __builtin_offsetof(snapshot_header_v2_t, save_wall_seconds);
    UINT64 sv = __builtin_offsetof(snapshot_header_v2_t, saved_time_str);
    if (off >= ts && off < ts + 8) return TRUE;
    if (off >= ws && off < ws + 8) return TRUE;
    if (off >= sv && off < sv + sizeof(((snapshot_header_v2_t *)0)->saved_time_str)) return TRUE;
    return FALSE;
}

/* Map a sub-offset within the 1024 B hw_state blob to a field name. */
static const char *snap_hwst_field(UINT64 so)
{
    static const char *seg[10] = { "es","cs","ss","ds","fs","gs",
                                   "gdtr","ldtr","idtr","tr" };
    if (so < 0xA0)               return seg[so / 0x10];
    if (so == HWST_CPL)          return "cpl";
    if (so >= HWST_EFER && so < HWST_EFER + 8) return "efer";
    if (so >= HWST_CR2  && so < HWST_CR2  + 8) return "cr2";
    if (so >= HWST_CR4  && so < HWST_CR4  + 8) return "cr4";
    if (so >= HWST_CR3  && so < HWST_CR3  + 8) return "cr3";
    if (so >= HWST_CR0  && so < HWST_CR0  + 8) return "cr0";
    if (so >= HWST_DR7  && so < HWST_DR7  + 8) return "dr7";
    if (so >= HWST_DR6  && so < HWST_DR6  + 8) return "dr6";
    if (so >= HWST_RFLAGS && so < HWST_RFLAGS + 8) return "rflags";
    if (so >= HWST_RIP  && so < HWST_RIP  + 8) return "rip";
    if (so >= HWST_RSP  && so < HWST_RSP  + 8) return "rsp";
    if (so >= HWST_RAX  && so < HWST_RAX  + 8) return "rax";
    if (so >= HWST_FPU)          return "fpu/sse";
    return "hw";
}

/* The CMOS device's vcmos_wall_secs is a LIVE real-time clock: it intentionally
 * keeps advancing while the guest is paused (it feeds the Setup-UI clock; the
 * guest-FACING RTC reads stay pause-aware and freeze).  So — like the header
 * timestamp — it legitimately differs between two saves taken at different real
 * times and is not a guest-execution divergence.  Its sub-second companion
 * vcmos_wall_frac_us rides the same raw-rdtsc anchor, so the masked range is the
 * whole 12-byte head of the payload (INT64 + UINT32), not just the seconds.
 * Walk the device-TLV stream to locate it so the diff oracle can mask it.
 * lo/hi receive the byte range (lo==hi==0 if no CMOS TLV). */
#define SNAP_CMOS_MAGIC  0x534F4D43u   /* 'CMOS' — MIRROR cmos.c cmos_snap_ops.magic */
static void snap_cmos_wall_range(const UINT8 *buf, UINT64 size, UINT64 *lo, UINT64 *hi)
{
    const snapshot_header_v2_t *h = (const snapshot_header_v2_t *)buf;
    UINT64 off = h->hw_state_offset + h->hw_state_size;   /* device TLV stream start */
    UINT64 end = h->ept_shadow_offset ? h->ept_shadow_offset : size;
    *lo = *hi = 0;
    while (off + sizeof(snapshot_tlv_hdr_t) <= end) {
        const snapshot_tlv_hdr_t *th = (const snapshot_tlv_hdr_t *)(buf + off);
        if (th->magic == 0 && th->size == 0) break;        /* sentinel ends the stream */
        if (th->magic == SNAP_CMOS_MAGIC) {                /* wall secs+frac @ payload+0 */
            *lo = off + sizeof(snapshot_tlv_hdr_t);
            *hi = *lo + 12;                                 /* INT64 + UINT32 */
            return;
        }
        off += sizeof(snapshot_tlv_hdr_t) + th->size;      /* size is the (patched) payload size */
    }
}

/* The VGA device's cs_counter is the text-mode blink countdown: vga_render (a
 * GUEST-clock timer, vga_device.c) decrements it once per produced frame to drive
 * the ~1.875 Hz text blink.  It is part of the saved VGA state but is NOT a guest-
 * CPU-execution result — it advances on the renderer's frame cadence, which keeps
 * running while the guest is paused so the hypervisor overlay stays live (the same
 * reason present_tick keeps compositing).  So between two saves taken moments apart
 * it can differ by a frame even though no guest instruction ran — like the CMOS wall
 * clock and the header timestamp, a legitimate non-divergence the oracle masks.  (A
 * deeper fix — fully freezing guest timers under tsc_pause — was rejected: it would
 * stall the on-screen refresh while a menu is up.)  Walk the device-TLV stream to
 * locate it (UINT32 at offsetof(cs_counter) in the VGA TLV payload). */
#define SNAP_VGA_MAGIC  0x20414756u   /* 'VGA ' — MIRROR vga_device.c vga_snap_ops.magic */
#define SNAP_VGA1_MAGIC 0x31414756u   /* 'VGA1' — §dual-head card 1, same payload */
static void snap_vga_blink_range(const UINT8 *buf, UINT64 size, UINT32 magic, UINT64 *lo, UINT64 *hi)
{
    const snapshot_header_v2_t *h = (const snapshot_header_v2_t *)buf;
    UINT64 off = h->hw_state_offset + h->hw_state_size;   /* device TLV stream start */
    UINT64 end = h->ept_shadow_offset ? h->ept_shadow_offset : size;
    *lo = *hi = 0;
    while (off + sizeof(snapshot_tlv_hdr_t) <= end) {
        const snapshot_tlv_hdr_t *th = (const snapshot_tlv_hdr_t *)(buf + off);
        if (th->magic == 0 && th->size == 0) break;
        if (th->magic == magic) {
            *lo = off + sizeof(snapshot_tlv_hdr_t) + __builtin_offsetof(vga_state_t, cs_counter);
            *hi = *lo + sizeof(((vga_state_t *)0)->cs_counter);   /* UINT32 */
            return;
        }
        off += sizeof(snapshot_tlv_hdr_t) + th->size;
    }
}

/* The CPUX device TLV carries the guest TSC — twice: the header field and the
 * MSR-0x10 entry (cpux_snap.c keeps it in both, the header for self-description).
 * The TSC is a FREE-RUNNING counter, not a guest-CPU-execution result: it advances
 * between the two saves the differential oracle takes, so a zero-tolerance byte
 * compare reports it on every case even when the jit and HV legs executed the
 * instruction identically (observed: tcpustr sweep, 444/444 cases, ONLY these bytes).
 * Same legitimate non-divergence as the CMOS wall clock and the VGA blink countdown
 * above — masked here, not in the test.  (Gap introduced with CPUX, cbbd6382.)
 * Walk the device-TLV stream, mask the header's tsc and the 0x10 entry's value. */
#define SNAP_CPUX_MAGIC 0x58555043u   /* 'CPUX' — MIRROR cpux_snap.c cpux_snap_ops.magic */
static void snap_cpux_tsc_ranges(const UINT8 *buf, UINT64 size,
                                 UINT64 *hlo, UINT64 *hhi, UINT64 *elo, UINT64 *ehi)
{
    const snapshot_header_v2_t *h = (const snapshot_header_v2_t *)buf;
    UINT64 off = h->hw_state_offset + h->hw_state_size;   /* device TLV stream start */
    UINT64 end = h->ept_shadow_offset ? h->ept_shadow_offset : size;
    *hlo = *hhi = *elo = *ehi = 0;
    while (off + sizeof(snapshot_tlv_hdr_t) <= end) {
        const snapshot_tlv_hdr_t *th = (const snapshot_tlv_hdr_t *)(buf + off);
        if (th->magic == 0 && th->size == 0) break;
        UINT64 payload = off + sizeof(snapshot_tlv_hdr_t);
        if (th->magic == SNAP_CPUX_MAGIC) {
            /* MIRROR cpux_snap.c: hdr = { UINT64 tsc; UINT32 smm_base; UINT8 smm_in,
             * smm_line, pad[2]; UINT32 msr_count; } then msr_count * { UINT32 index;
             * UINT32 pad; UINT64 value; }.  Anything smaller is a runt — mask nothing. */
            const UINT64 HDRSZ = 20, ENTSZ = 16;
            if (th->size < HDRSZ) return;
            *hlo = payload; *hhi = payload + 8;            /* hdr.tsc */
            UINT32 n = *(const UINT32 *)(buf + payload + 16);   /* msr_count */
            for (UINT32 i = 0; i < n && HDRSZ + (UINT64)(i + 1) * ENTSZ <= th->size; i++) {
                UINT64 e = payload + HDRSZ + (UINT64)i * ENTSZ;
                if (*(const UINT32 *)(buf + e) == 0x10u) {  /* IA32_TIME_STAMP_COUNTER */
                    *elo = e + 8; *ehi = e + 16;            /* entry.value */
                    break;
                }
            }
            return;
        }
        off = payload + th->size;
    }
}

/* MVDBG: which device TLV (and payload sub-offset) does a device-section byte
 * offset fall in?  Returns the device magic, *poff = byte offset within payload. */
static UINT32 snap_device_magic_at(const UINT8 *buf, UINT64 size, UINT64 off, UINT64 *poff)
{
    const snapshot_header_v2_t *h = (const snapshot_header_v2_t *)buf;
    UINT64 p = h->hw_state_offset + h->hw_state_size;
    UINT64 end = h->ept_shadow_offset ? h->ept_shadow_offset : size;
    *poff = 0;
    while (p + sizeof(snapshot_tlv_hdr_t) <= end) {
        const snapshot_tlv_hdr_t *th = (const snapshot_tlv_hdr_t *)(buf + p);
        if (th->magic == 0 && th->size == 0) break;
        UINT64 payload = p + sizeof(snapshot_tlv_hdr_t);
        UINT64 tlv_end = payload + th->size;
        if (off >= p && off < tlv_end) { *poff = (off >= payload) ? off - payload : 0; return th->magic; }
        p = tlv_end;
    }
    return 0;
}

BOOLEAN snapshot_mem_equal(const UINT8 *a, UINT64 sa, const UINT8 *b, UINT64 sb)
{
    const snapshot_header_v2_t *ha = (const snapshot_header_v2_t *)a;
    UINT64 n = (sa < sb) ? sa : sb;
    UINT32 ndiff_all = 0;   /* report EVERY differing byte (capped), not just the first —
                             * a fault-path-vs-resolve divergence touches many fields, and
                             * seeing them all (segs + regs + RAM) tells path-divergence from
                             * a single transient apart at a glance. */
    UINT64 cmos_lo = 0, cmos_hi = 0;
    snap_cmos_wall_range(a, sa, &cmos_lo, &cmos_hi);   /* CMOS live wall clock — volatile */
    UINT64 vga_lo = 0, vga_hi = 0, vga1_lo = 0, vga1_hi = 0;
    snap_vga_blink_range(a, sa, SNAP_VGA_MAGIC,  &vga_lo,  &vga_hi);    /* VGA text-blink countdown — render cadence */
    snap_vga_blink_range(a, sa, SNAP_VGA1_MAGIC, &vga1_lo, &vga1_hi);   /* §dual-head card 1's */
    UINT64 tsc_hlo = 0, tsc_hhi = 0, tsc_elo = 0, tsc_ehi = 0;
    snap_cpux_tsc_ranges(a, sa, &tsc_hlo, &tsc_hhi, &tsc_elo, &tsc_ehi);   /* CPUX TSC — free-running */
    for (UINT64 off = 0; off < n; off++) {
        if (off < SNAPSHOT_HEADER_SIZE && snap_off_is_volatile(off)) continue;
        if (off >= cmos_lo && off < cmos_hi) continue;   /* CMOS vcmos_wall_secs: real-time, masked */
        if (off >= vga_lo && off < vga_hi) continue;     /* VGA cs_counter: blink cadence, masked */
        if (off >= vga1_lo && off < vga1_hi) continue;   /* card 1's */
        if (off >= tsc_hlo && off < tsc_hhi) continue;   /* CPUX hdr.tsc: free-running, masked */
        if (off >= tsc_elo && off < tsc_ehi) continue;   /* CPUX MSR 0x10 value: same TSC */
        if (a[off] == b[off]) continue;
        const char *sec = "device"; const char *fld = "";
        if (off < SNAPSHOT_HEADER_SIZE) {
            sec = "header";
        } else if (off >= ha->hw_state_offset &&
                   off <  ha->hw_state_offset + ha->hw_state_size) {
            sec = "hw_state"; fld = snap_hwst_field(off - ha->hw_state_offset);
        } else if (ha->memory_offset && off >= ha->memory_offset) {
            sec = "memory";
        } else if (ha->ept_shadow_offset && off >= ha->ept_shadow_offset) {
            sec = "ept";
        }
        serial_print("[snapcmp] DIFF found\n");
        serial_printf("[snapcmp]   off=%d\n", (INT64)off);
        serial_printf("[snapcmp]   sec=%a fld=%a\n", sec, fld);
        if (sec[0] == 'm')     /* 게스트 물리 주소로도 — 파일 오프셋은 사람이 못 옮긴다 */
            serial_printf("[snapcmp]   gpa=%x\n", (UINT64)(off - ha->memory_offset));
        if (sec[0] == 'd') {   /* device — identify which device TLV + payload sub-offset */
            UINT64 poff = 0;
            UINT32 m = snap_device_magic_at(a, sa, off, &poff);
            serial_printf("[snapcmp]   dev=%c%c%c%c poff=%d\n",
                          (UINT64)(m & 0xff), (UINT64)((m >> 8) & 0xff),
                          (UINT64)((m >> 16) & 0xff), (UINT64)((m >> 24) & 0xff), (INT64)poff);
        }
        serial_printf("[snapcmp]   a=%x b=%x\n", (UINT64)a[off], (UINT64)b[off]);
        /* hw_state rflags: dump BOTH full values so the differing flag bits are
         * visible at a glance — i = jit/JIT leg, n = native/HV leg. */
        if (sec[0] == 'h' && sec[1] == 'w') {
            UINT64 so = off - ha->hw_state_offset;
            if (so >= HWST_RFLAGS && so < HWST_RFLAGS + 8) {
                UINT64 fb = ha->hw_state_offset + HWST_RFLAGS, ra = 0, rb = 0;
                for (int i = 0; i < 8; i++) { ra |= (UINT64)a[fb + i] << (8 * i);
                                              rb |= (UINT64)b[fb + i] << (8 * i); }
                serial_printf("[snapcmp]   rflags i=%x n=%x xor=%x\n",
                              (UINT64)ra, (UINT64)rb, (UINT64)(ra ^ rb));
            }
        }
        if (++ndiff_all >= 60u) break;   /* log every diff up to a cap, then stop the flood */
        continue;
    }
    if (ndiff_all) return FALSE;         /* any diff → not equal */
    if (sa != sb) {
        serial_printf("[snapcmp] DIFF size a=%d b=%d (equal up to %d)\n",
                      (INT64)sa, (INT64)sb, (INT64)n);
        return FALSE;
    }
    return TRUE;
}
#endif

/* ================================================================== */
/* Deferred snapshot work — run BY the vCPU thread, while it is parked  */
/* ================================================================== */
/*
 * A snapshot load rewrites all of guest RAM plus every device's state; a save
 * reads the same.  Neither may run concurrently with the guest, and both must
 * run on the thread that owns the vCPU:
 *
 *   - Concurrency.  The pause gate in vcpu_run (`while (ui_is_guest_paused())
 *     host_pause_idle();`) is ADVISORY and un-acknowledged: setting the UI mode
 *     does not stop the guest, it only asks it to stop the next time it reaches
 *     the top of the loop — and it can be inside KVM_RUN or a long JIT block.
 *     The quick-save/quick-load hotkeys never even set that mode: they are
 *     dispatched from a kbd_dev notify callback on the HOST INPUT thread with
 *     the UI still in RUNNING.  Measured: module-load traces interleaved with
 *     the guest's own [jit-yield] lines, the guest reading half-restored
 *     memory and executing it, #UD storms at addresses holding valid code, and
 *     the machine resetting.  Quiescing properly took that from 122-294 storm
 *     events to ZERO.
 *   - Thread affinity.  Loading CPU state goes through KVM vcpu ioctls, which
 *     are only valid from the vCPU's owning thread.  Measured: with the guest
 *     correctly parked but the load driven from another thread, the load stalls
 *     for good right after the EPT phase — where the CPU/RAM restore begins.
 *
 * Both constraints have the same answer: the requester only ENQUEUES, and the
 * vCPU thread performs the work itself at a safe point, then acknowledges.  The
 * boot auto-load path already satisfies both by construction (it runs on the
 * vCPU thread before the guest has ever executed) and takes the inline path.
 */
typedef enum { SNAP_DEFER_NONE = 0, SNAP_DEFER_LOAD, SNAP_DEFER_SAVE,
               SNAP_DEFER_SELFCHECK, SNAP_DEFER_SAVE_DEBUG } snap_defer_op_t;

static volatile snap_defer_op_t g_defer_op;      /* request, written by requester */
static volatile UINT8           g_defer_slot;
static volatile BOOLEAN         g_defer_done;    /* ack, written by the vCPU thread */
static volatile EFI_STATUS      g_defer_st;
static volatile BOOLEAN         g_defer_started; /* the vCPU took the op (no timeout after this) */

/* §snap-progress — a deferred op is waiting for the vCPU's safe point.  The HLT waits (JIT idle ·
 * KVM park) leave on this like on a UI pause: a halted guest with frozen time (Quick Save pauses
 * the TSC first) has no IRQ coming to end its HLT — measured 2026-11-22, Win98 idle: every Quick
 * Save timed out with the vCPU cycling in its HLT poll. */
BOOLEAN snapshot_deferred_pending(void)
{
    return __atomic_load_n(&g_defer_op, __ATOMIC_ACQUIRE) != SNAP_DEFER_NONE;
}

/* Called by the vCPU loop at its safe point (top of vcpu_run, guest between
 * instructions).  Performs any queued op and acknowledges it. */
void snapshot_service_deferred(void)
{
    if (g_defer_op == SNAP_DEFER_NONE) return;
    /* Take it atomically — the requester may be withdrawing a timed-out op (CAS) right now. */
    snap_defer_op_t op = __atomic_exchange_n(&g_defer_op, SNAP_DEFER_NONE, __ATOMIC_SEQ_CST);
    if (op == SNAP_DEFER_NONE) return;
    g_defer_started = TRUE;                     /* the requester stops counting toward its timeout */
    serial_printf("[SNAP] servicing deferred %a slot=%d on the vCPU thread\n",
                  op == SNAP_DEFER_LOAD ? "load"
                  : op == SNAP_DEFER_SAVE ? "save"
                  : op == SNAP_DEFER_SAVE_DEBUG ? "save-debug" : "self-check",
                  (INT64)g_defer_slot);
    UINT8 slot = g_defer_slot;
    EFI_STATUS st = (op == SNAP_DEFER_LOAD)       ? snapshot_load(slot)
                  : (op == SNAP_DEFER_SAVE)       ? snapshot_save(slot)
                  : (op == SNAP_DEFER_SAVE_DEBUG) ? snapshot_save_debug()
                                                  : snapshot_self_check(slot);
    g_defer_st = st;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    g_defer_done = TRUE;                        /* release the requester */
}

/* Queue `op` for the vCPU thread and block until it reports back.  Runs inline
 * when the caller already IS the vCPU thread (boot auto-load, the console
 * self-check) — queueing there would wait on itself. */
static EFI_STATUS snapshot_defer_to_vcpu(snap_defer_op_t op, UINT8 slot)
{
    if (bsp_is_vcpu_thread())
        return (op == SNAP_DEFER_LOAD)       ? snapshot_load(slot)
             : (op == SNAP_DEFER_SAVE)       ? snapshot_save(slot)
             : (op == SNAP_DEFER_SAVE_DEBUG) ? snapshot_save_debug()
                                             : snapshot_self_check(slot);

    g_defer_done    = FALSE;
    g_defer_started = FALSE;
    g_defer_st      = EFI_SUCCESS;
    g_defer_slot    = slot;
    g_prog_pos      = 0;
    g_prog_cancel   = FALSE;
    g_prog_deferred = TRUE;                     /* §snap-progress — the callback runs here */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    g_defer_op   = op;

    /* Get the vCPU out to its safe point.  BOTH kicks are needed because the two
     * execution modes stop for different things:
     *   - KVM_RUN: bsp_kick()'s signal makes the ioctl return EINTR.
     *   - JIT: a signal does NOT stop the JIT's block run loop.  The
     *     preempt handler only sets g_jit_exit, whose doorbell DRAINS host
     *     events and keeps the JIT running — so vcpu_run's loop top is essentially
     *     never re-reached in steady state.  Measured: with only bsp_kick() the
     *     request timed out after 20 s while the guest ran normally.
     *     jit_request_exit() lands a termination code that unwinds jit_run
     *     at its loop foot, back to vcpu_run and the safe point. */
    bsp_kick();
    jit_request_exit(JIT_EXIT_REQUESTED_EXT);

    /* Bounded wait for the vCPU to TAKE the op: a vCPU that never reaches its safe point must
     * surface as a failed snapshot, not as a hung UI thread.  Re-kick periodically in case the
     * first signal landed while the guest was mid-exit.  Once taken, the op runs to the end — a
     * big RAM to a slow disk may need longer than any fixed bound, and giving up mid-write left
     * a half file (the progress callback below is the user's Esc). */
    UINT32 spin = 0;
    while (!__atomic_load_n(&g_defer_done, __ATOMIC_ACQUIRE)) {
        if (!g_defer_started) {
            if (spin >= 20000) {
                /* Withdraw — but the vCPU may take it this very moment; only a CAS decides. */
                snap_defer_op_t want = op;
                if (__atomic_compare_exchange_n(&g_defer_op, &want, SNAP_DEFER_NONE, FALSE,
                                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                    serial_print("[SNAP] deferred op TIMED OUT waiting for the vCPU thread\n");
                    g_prog_deferred = FALSE;
                    return EFI_TIMEOUT;
                }
            } else if ((spin % 200) == 199) {
                bsp_kick();
                jit_request_exit(JIT_EXIT_REQUESTED_EXT);
            }
        }
        if ((spin % 20) == 0 && g_progress_cb &&
            !g_progress_cb(__atomic_load_n(&g_prog_pos, __ATOMIC_RELAXED), g_progress_arg))
            __atomic_store_n(&g_prog_cancel, TRUE, __ATOMIC_RELEASE);
        usleep(1000);
        spin++;
    }
    g_prog_deferred = FALSE;
    return g_defer_st;
}

EFI_STATUS snapshot_load_on_vcpu(UINT8 slot)
{
    return snapshot_defer_to_vcpu(SNAP_DEFER_LOAD, slot);
}

EFI_STATUS snapshot_save_on_vcpu(UINT8 slot)
{
    return snapshot_defer_to_vcpu(SNAP_DEFER_SAVE, slot);
}

/* ★The self-check is save -> load -> save -> diff, and the THREE steps have to
 * run with no guest execution between them — otherwise the guest advances
 * between the two saves and the diff reports that drift as a lossy module.  So
 * the whole sequence is one deferred op, not three: queueing them separately
 * would leave the guest running in the gaps and reintroduce exactly the noise
 * the check exists to detect.  (The long-standing `pit` diff, its counter one
 * tick apart between A and B, is that drift.) */
EFI_STATUS snapshot_self_check_on_vcpu(UINT8 slot)
{
    return snapshot_defer_to_vcpu(SNAP_DEFER_SELFCHECK, slot);
}

/* The debug console's `snap` — the same contract as every other save: the
 * vCPU thread does it at its safe point.  It used to run on the console's
 * thread with no word to the vCPU, which is why it «worked» exactly when the
 * menu's save timed out: the guest was still executing under the console. */
EFI_STATUS snapshot_save_debug_on_vcpu(void)
{
    return snapshot_defer_to_vcpu(SNAP_DEFER_SAVE_DEBUG, 0xFF);
}

EFI_STATUS snapshot_load(UINT8 slot)
{
    /* §same-file-two-paths — 슬롯 255 = SNAPINIT.BIN, 부팅 로드가 쓰는 «바로 그»
     * 파일.  「같은 스냅샷인데 부팅 로드는 되고 중간 로드는 깨진다」를 파일 차이
     * 없이 가르기 위한 진단 경로다: 같은 바이트를 두 경로로 실어 보고, 기계가
     * 갈리면 차이는 정의상 스냅샷 밖에 있다.
     * (SNAP_KEEP_INIT=1 로 부팅 소비 삭제를 막아야 살아 있다.) */
    if (slot == SNAPSHOT_INIT_PSEUDO_SLOT)
        return snapshot_load_from_path(META_PATH_SNAPSHOT "/SNAPINIT.BIN",
                                       SNAPSHOT_EXPECT_SLOT_ANY);
    if (slot >= SNAPSHOT_MAX_SLOTS)
        return EFI_INVALID_PARAMETER;
    char path[SNAPSHOT_PATH_MAX];
    snapshot_path(path, slot);
    /* §snap-name — the file is the identity; slot numbers are rebound each scan, so a file's
     * slot_id (the slot it was saved from) says nothing — don't check it. */
    EFI_STATUS st = snapshot_load_from_path(path, SNAPSHOT_EXPECT_SLOT_ANY);
    if (!EFI_ERROR(st)) macro_post_machine("snapshot_loaded");   /* §mac-snap — machine("snapshot_loaded") */
    return st;
}

/* TRUE only for the duration of the boot autoload (snapshot_load_initial).  The
 * boot autoload is ALWAYS programmatic — an initial_state baked by make-repro,
 * never the interactive Ctrl+Alt+Insert quick-save.  Devices whose load applies
 * a hotkey-specific workaround gate on this: e.g. the i8042 injects modifier
 * RELEASE scancodes on load to clear the Ctrl+Alt the quick-save hotkey leaves
 * held — but a programmatic snapshot has no held modifiers, so that injection
 * would spuriously drive IRQ1 at resume (vectoring the guest into the kbd ISR
 * before the restored PC runs). */
static BOOLEAN g_load_is_autoload = FALSE;
BOOLEAN snapshot_load_is_autoload(void) { return g_load_is_autoload; }

EFI_STATUS snapshot_load_initial(void)
{
    /* Reserved path — slot_id check skipped because the file can be
     * sourced from any user slot or from chk-cmd snap-debug. */
    g_load_is_autoload = TRUE;
    EFI_STATUS st = snapshot_load_from_path(META_PATH_SNAPSHOT "/SNAPINIT.BIN",
                                            SNAPSHOT_EXPECT_SLOT_ANY);
    g_load_is_autoload = FALSE;

    /* §snapinit-once — 실린 뒤에는 파일을 지운다.
     *
     * SNAPINIT 은 «부팅 직후 한 번» 을 위한 것인데, 이 경로는 게스트 리셋마다 다시
     * 돌아 재부팅을 시킬 때마다 그 장면으로 되감았다.  인앱 재부팅이 실험을 처음으로
     * 되돌리는 것도, 앞선 디스크 위에 옛 메모리를 얹어 산출물을 조용히 깨뜨리는 것도
     * 같은 뿌리다.  지워 버리면 재로드가 원천적으로 불가능해진다.
     *
     * ini 자산은 손실이 아니다 — 이미지는 켤 때마다 합성되므로 다음 실행에 다시 실린다. */
    if (!EFI_ERROR(st) && getenv("SNAP_KEEP_INIT")) {
        printf("[SNAP] ★SNAP_KEEP_INIT — SNAPINIT.BIN 을 남긴다 "
               "(§same-file-two-paths 진단.  리셋하면 되감는다)\n");
    } else if (!EFI_ERROR(st)) {
        if (!EFI_ERROR(meta_unlink(META_PATH_SNAPSHOT "/SNAPINIT.BIN")))
            printf("[SNAP] SNAPINIT.BIN 소비 완료 — 삭제했다 (리셋해도 되감지 않는다)\n");
        else
            printf("[SNAP] ★SNAPINIT.BIN 삭제 실패 — 리셋 시 되감을 수 있다\n");
    }
    return st;
}

/* ================================================================== */
/* Slot existence check                                                 */
/* ================================================================== */

BOOLEAN snapshot_slot_valid(UINT8 slot)
{
    if (slot >= SNAPSHOT_MAX_SLOTS) return FALSE;
    if (!meta_is_mounted())          return FALSE;
    char path[SNAPSHOT_PATH_MAX];
    snapshot_path(path, slot);
    return meta_file_exists(path);
}

BOOLEAN snapshot_initial_present(void)
{
    if (!meta_is_mounted()) return FALSE;
    return meta_file_exists(META_PATH_SNAPSHOT "/SNAPINIT.BIN");
}

EFI_STATUS snapshot_delete(UINT8 slot)
{
    if (slot >= SNAPSHOT_MAX_SLOTS) return EFI_INVALID_PARAMETER;
    if (!meta_is_mounted())          return EFI_NOT_READY;
    char path[SNAPSHOT_PATH_MAX];
    snapshot_path(path, slot);
    EFI_STATUS st = meta_file_exists(path) ? meta_unlink(path) : EFI_SUCCESS;
    if (!EFI_ERROR(st)) snapshot_unbind(slot);   /* §snap-name — the name is free again */
    return st;
}

/* ================================================================== */
/* Metadata API                                                         */
/* ================================================================== */

/* pending_meta state lives at file-scope above snapshot_save (forward
 * decl) so save can read it. */

void snapshot_set_pending_meta(const char *label,
                               UINT8 mode_kind, UINT8 mode_bpp,
                               UINT32 mode_w, UINT32 mode_h)
{
    snap_memset(pending_meta.label, 0, sizeof(pending_meta.label));
    if (label) {
        UINT32 i = 0;
        while (label[i] && i < sizeof(pending_meta.label) - 1) {
            pending_meta.label[i] = label[i];
            i++;
        }
    }
    pending_meta.mode_kind = mode_kind;
    pending_meta.mode_bpp  = mode_bpp;
    pending_meta.mode_w    = mode_w;
    pending_meta.mode_h    = mode_h;
    pending_meta.set       = TRUE;
}

EFI_STATUS snapshot_peek_metadata(UINT8 slot, snapshot_metadata_t *out)
{
    if (!out) return EFI_INVALID_PARAMETER;
    snap_memset(out, 0, sizeof(*out));
    if (slot >= SNAPSHOT_MAX_SLOTS) return EFI_INVALID_PARAMETER;
    if (!meta_is_mounted())          return EFI_NOT_READY;

    char path[SNAPSHOT_PATH_MAX];
    snapshot_path(path, slot);
    if (!meta_file_exists(path))    return EFI_NOT_FOUND;

    meta_file_t *f = NULL;
    EFI_STATUS st = meta_open(path, META_MODE_READ, &f);
    if (EFI_ERROR(st)) return st;

    snapshot_header_v2_t hdr;
    UINTN n = 0;
    st = meta_read(f, &hdr, sizeof(hdr), &n);
    UINT64 fsize = meta_size(f);
    meta_close(f);
    if (EFI_ERROR(st))               return st;
    if (n != sizeof(hdr))            return EFI_END_OF_FILE;
    if (hdr.magic   != SNAPSHOT_FILE_MAGIC ||
        hdr.version != SNAPSHOT_FILE_VERSION) {
        return EFI_COMPROMISED_DATA;
    }

    out->valid             = TRUE;
    /* compatible = the load engine (validate_header) will accept this.  Gated
     * by GUEST virtual-HW config ONLY — RAM/VRAM size, PCI inventory, disk
     * topology.  ★호스트측 재빌드는 여기 없다: 스냅샷 레이아웃을 바꾼 게
     * 아닌 한 .efi 를 다시 빌드했다는 사실은 호환성과 무관하다(빌드 식별자
     * 자체를 2026-08-01 에 제거했다 — validate_header 주석 참조).
     * hw_state/pending_event/pending_vintr 은 backend-neutral 이라 SVM↔VMX
     * 로드도 된다 — backend_id 는 정보용. */
    out->compatible        =
        (hdr.guest_ram_mb       == g_guest_ram_mb) &&
        (hdr.vga_vram_mb        == vga_vram_alloc_mb()) &&
        (hdr.pci_inventory_hash == compute_pci_inventory_hash()) &&
        (hdr.disk_topology_hash == compute_disk_topology_hash() ||
         hdr.disk_topology_hash == topology_hash_with_usb());
    out->backend_id        = hdr.backend_id;
    out->save_wall_seconds = hdr.save_wall_seconds;
    out->guest_ram_mb      = hdr.guest_ram_mb;
    out->mode_kind         = hdr.mode_kind;
    out->mode_bpp          = hdr.mode_bpp;
    out->mode_w            = hdr.mode_w;
    out->mode_h            = hdr.mode_h;
    snap_memcpy(out->label, hdr.label, sizeof(hdr.label));
    out->label[sizeof(out->label) - 1] = 0;   /* defensive */
    snap_memcpy(out->saved_time_str, hdr.saved_time_str, sizeof(hdr.saved_time_str));
    out->saved_time_str[sizeof(out->saved_time_str) - 1] = 0;
    out->file_size         = fsize;
    return EFI_SUCCESS;
}

UINT64 snapshot_estimate_save_bytes(void)
{
    /* Mirror of snapshot_save 의 write 시퀀스 — 헤더 + hw_state + device
     * TLV 들 + sentinel + EPT shadow + guest RAM + 옵션 thumb. */
    UINT64 bytes = SNAPSHOT_HEADER_SIZE + SNAPSHOT_HW_SIZE;
    for (snapshot_device_ops_t *ops = device_list_head; ops; ops = ops->next) {
        bytes += sizeof(snapshot_tlv_hdr_t);
        bytes += ops->estimate ? ops->estimate() :
                 (ops->size ? ops->size() : 0);
    }
    bytes += sizeof(snapshot_tlv_hdr_t);  /* end-of-stream sentinel */
    bytes += estimate_ept_shadow_bytes();
    bytes += estimate_memory_stream();   /* save_memory_stream 과 같은 페이지 소스 */
    if (pending_thumb.set)
        bytes += (UINT64)pending_thumb.w * pending_thumb.h * 3u;
    return bytes;
}

void snapshot_set_pending_thumb(const void *src_packed, UINT32 w, UINT32 h)
{
    if (!src_packed || w == 0 || h == 0 ||
        w > SNAPSHOT_THUMB_MAX_W || h > SNAPSHOT_THUMB_MAX_H) {
        pending_thumb.set = FALSE;
        return;
    }
    pending_thumb.w = w;
    pending_thumb.h = h;
    UINTN bytes = (UINTN)w * h * 3u;
    snap_memcpy(pending_thumb.buf, src_packed, bytes);
    pending_thumb.set = TRUE;
}

EFI_STATUS snapshot_peek_thumb(UINT8 slot, void *out_buf,
                               UINT32 *out_w, UINT32 *out_h)
{
    if (!out_buf) return EFI_INVALID_PARAMETER;
    if (slot >= SNAPSHOT_MAX_SLOTS) return EFI_INVALID_PARAMETER;
    if (!meta_is_mounted())          return EFI_NOT_READY;

    char path[SNAPSHOT_PATH_MAX];
    snapshot_path(path, slot);
    if (!meta_file_exists(path))    return EFI_NOT_FOUND;

    meta_file_t *f = NULL;
    EFI_STATUS st = meta_open(path, META_MODE_READ, &f);
    if (EFI_ERROR(st)) return st;

    snapshot_header_v2_t hdr;
    UINTN n = 0;
    st = meta_read(f, &hdr, sizeof(hdr), &n);
    if (EFI_ERROR(st) || n != sizeof(hdr)) {
        meta_close(f);
        return EFI_ERROR(st) ? st : EFI_END_OF_FILE;
    }
    if (hdr.magic   != SNAPSHOT_FILE_MAGIC ||
        hdr.version != SNAPSHOT_FILE_VERSION) {
        meta_close(f);
        return EFI_COMPROMISED_DATA;
    }
    if (hdr.thumb_offset == 0 ||
        hdr.thumb_w == 0 || hdr.thumb_h == 0 ||
        hdr.thumb_w > SNAPSHOT_THUMB_MAX_W ||
        hdr.thumb_h > SNAPSHOT_THUMB_MAX_H ||
        hdr.thumb_size != hdr.thumb_w * hdr.thumb_h * 3u) {
        /* 구 빌드 (thumb 섹션 없음) 또는 사이즈 불일치 — 본 함수 호출자
         * 는 EFI_NOT_FOUND 받고 placeholder 표시. */
        meta_close(f);
        return EFI_NOT_FOUND;
    }

    st = meta_seek(f, hdr.thumb_offset);
    if (!EFI_ERROR(st)) {
        st = meta_read(f, out_buf, hdr.thumb_size, &n);
        if (!EFI_ERROR(st) && n != hdr.thumb_size) st = EFI_END_OF_FILE;
    }
    meta_close(f);
    if (!EFI_ERROR(st)) {
        if (out_w) *out_w = hdr.thumb_w;
        if (out_h) *out_h = hdr.thumb_h;
    }
    return st;
}

/* In-place label update: read header, modify label bytes, write back.
 * Other fields (timestamp, hashes, layout offsets) are preserved. */
EFI_STATUS snapshot_set_label(UINT8 slot, const char *label)
{
    if (slot >= SNAPSHOT_MAX_SLOTS) return EFI_INVALID_PARAMETER;
    if (!meta_is_mounted())          return EFI_NOT_READY;

    char path[SNAPSHOT_PATH_MAX];
    snapshot_path(path, slot);
    if (!meta_file_exists(path))    return EFI_NOT_FOUND;

    meta_file_t *f = NULL;
    EFI_STATUS st = meta_open(path, META_MODE_READ | META_MODE_WRITE, &f);
    if (EFI_ERROR(st)) return st;

    snapshot_header_v2_t hdr;
    UINTN n = 0;
    st = meta_read(f, &hdr, sizeof(hdr), &n);
    if (EFI_ERROR(st) || n != sizeof(hdr)) {
        meta_close(f);
        return EFI_ERROR(st) ? st : EFI_END_OF_FILE;
    }
    if (hdr.magic != SNAPSHOT_FILE_MAGIC) {
        meta_close(f);
        return EFI_COMPROMISED_DATA;
    }

    snap_memset(hdr.label, 0, sizeof(hdr.label));
    if (label) {
        UINT32 i = 0;
        while (label[i] && i < sizeof(hdr.label) - 1) {
            hdr.label[i] = label[i];
            i++;
        }
    }

    st = meta_seek(f, 0);
    if (!EFI_ERROR(st)) {
        snap_memset(io_buf, 0, SNAPSHOT_HEADER_SIZE);
        snap_memcpy(io_buf, &hdr, sizeof(hdr));
        st = meta_write(f, io_buf, SNAPSHOT_HEADER_SIZE);
    }
    meta_close(f);
    return st;
}

/* ================================================================== */
/* Self-check — save → load → save → byte-diff                         */
/*                                                                     */
/* Two saves of the same paused state must produce byte-identical     */
/* files except the timestamp_tsc / save_wall_seconds header fields   */
/* (rdtsc reads physical TSC even when virtual tsc_now() is paused).  */
/* If the diff fails, the runtime serialization is missing state — a  */
/* device load callback didn't fully reproduce what its save captured.*/
/* ================================================================== */

#define SNAP_DIFF_CHUNK  (sizeof(io_buf))

static int snap_memcmp(const void *a, const void *b, UINTN n)
{
    const UINT8 *p = a, *q = b;
    for (UINTN i = 0; i < n; i++)
        if (p[i] != q[i]) return (int)p[i] - (int)q[i];
    return 0;
}

/* Find first differing byte in two equal-size buffers; -1 if equal. */
static INT64 first_diff_offset(const UINT8 *a, const UINT8 *b, UINTN n)
{
    for (UINTN i = 0; i < n; i++)
        if (a[i] != b[i]) return (INT64)i;
    return -1;
}

/* Compare `bytes` from two open files at their current positions.
 * Returns EFI_SUCCESS on full match.  On mismatch, logs both the
 * absolute file offset and the offset relative to section_start
 * (useful when section_start = the TLV payload start, so the
 * relative offset maps directly to a struct offsetof). */
static EFI_STATUS diff_file_range(meta_file_t *fa, meta_file_t *fb,
                                  UINT64 section_start, UINT64 bytes,
                                  const char *section)
{
    UINT64 done = 0;
    while (done < bytes) {
        UINT64 n = bytes - done;
        if (n > SNAP_DIFF_CHUNK) n = SNAP_DIFF_CHUNK;

        UINTN got_a = 0, got_b = 0;
        EFI_STATUS st = meta_read(fa, io_buf,  n, &got_a);
        if (EFI_ERROR(st)) return st;
        st = meta_read(fb, io_buf2, n, &got_b);
        if (EFI_ERROR(st)) return st;
        if (got_a != n || got_b != n) {
            serial_printf("[SNAP] diff %a: short read (a=%d b=%d want=%d)\n",
                          section, (INT64)got_a, (INT64)got_b, (INT64)n);
            return EFI_END_OF_FILE;
        }

        INT64 d = first_diff_offset(io_buf, io_buf2, (UINTN)n);
        if (d >= 0) {
            UINT64 rel_off = done + (UINT64)d;
            UINT64 abs_off = section_start + rel_off;
            serial_printf(
                "[SNAP] diff %a: mismatch at file=%x section_off=%d\n",
                section, abs_off, (INT64)rel_off);
            UINTN ctx_lo = (UINTN)d > 8 ? (UINTN)d - 8 : 0;
            UINTN ctx_hi = ctx_lo + 16 > (UINTN)n ? (UINTN)n : ctx_lo + 16;
            serial_print("[SNAP]   A:");
            for (UINTN i = ctx_lo; i < ctx_hi; i++)
                serial_printf(" %x", (UINT64)io_buf[i]);
            serial_print("\n[SNAP]   B:");
            for (UINTN i = ctx_lo; i < ctx_hi; i++)
                serial_printf(" %x", (UINT64)io_buf2[i]);
            serial_print("\n");
            return EFI_COMPROMISED_DATA;
        }
        done += n;
    }
    return EFI_SUCCESS;
}

/* Walk both TLV streams in lockstep, comparing each module's payload
 * separately so the report names the offending module rather than just
 * "TLV stream byte 0x1234". */
static EFI_STATUS diff_tlv_streams(meta_file_t *fa, meta_file_t *fb,
                                   UINT64 stream_base)
{
    UINT64 abs_off = stream_base;
    BOOLEAN any_diff = FALSE;   /* Report ALL diffing modules (continue past
                                 * each) instead of stopping at the first — e.g.
                                 * i8042's load injects modifier-release breaks
                                 * (non-idempotent by design) and would else
                                 * mask every module after it in the stream. */
    for (;;) {
        snapshot_tlv_hdr_t ha, hb;
        UINTN got_a = 0, got_b = 0;
        EFI_STATUS st = meta_read(fa, &ha, sizeof(ha), &got_a);
        if (EFI_ERROR(st)) return st;
        st = meta_read(fb, &hb, sizeof(hb), &got_b);
        if (EFI_ERROR(st)) return st;
        if (got_a != sizeof(ha) || got_b != sizeof(hb))
            return EFI_END_OF_FILE;

        if (ha.magic != hb.magic || ha.version != hb.version ||
            ha.fingerprint != hb.fingerprint || ha.size != hb.size) {
            serial_printf(
                "[SNAP] diff TLV header at offset %x: "
                "A magic=%x ver=%x fp=%x size=%d / "
                "B magic=%x ver=%x fp=%x size=%d\n",
                abs_off,
                (UINT64)ha.magic, (UINT64)ha.version,
                (UINT64)ha.fingerprint, (INT64)ha.size,
                (UINT64)hb.magic, (UINT64)hb.version,
                (UINT64)hb.fingerprint, (INT64)hb.size);
            return EFI_COMPROMISED_DATA;
        }
        abs_off += sizeof(ha);

        /* End-of-stream sentinel { 0, 0, 0, 0 }. */
        if (ha.magic == 0 && ha.size == 0)
            return any_diff ? EFI_COMPROMISED_DATA : EFI_SUCCESS;

        /* Resolve module name for diagnostics. */
        char nm[8] = "????";
        snapshot_device_ops_t *ops = find_device(ha.magic);
        if (ops && ops->name) {
            UINTN i = 0;
            while (i < sizeof(nm) - 1 && ops->name[i]) {
                nm[i] = ops->name[i]; i++;
            }
            nm[i] = 0;
        }

        if (ha.size > 0) {
            UINT32 skip = (ops && ops->self_check_skip_bytes < ha.size)
                            ? ops->self_check_skip_bytes : 0;
            if (skip) {
                EFI_STATUS sk = meta_seek(fa, abs_off + skip);
                if (!EFI_ERROR(sk))
                    sk = meta_seek(fb, abs_off + skip);
                if (EFI_ERROR(sk)) return sk;
            }
            EFI_STATUS dst = diff_file_range(
                fa, fb, abs_off + skip, ha.size - skip, nm);
            if (EFI_ERROR(dst)) {
                serial_printf("[SNAP] diff in module %a (magic=%x)\n",
                              nm, (UINT64)ha.magic);
                any_diff = TRUE;
                /* diff_file_range leaves fa/fb mid-module on mismatch; re-seek
                 * both to the module end so the next TLV header reads cleanly. */
                EFI_STATUS sk = meta_seek(fa, abs_off + ha.size);
                if (!EFI_ERROR(sk)) sk = meta_seek(fb, abs_off + ha.size);
                if (EFI_ERROR(sk)) return sk;
            }
            abs_off += ha.size;
        }
    }
}

EFI_STATUS snapshot_self_check(UINT8 slot)
{
    if (slot >= SNAPSHOT_MAX_SLOTS - 1) {
        serial_printf("[SNAP] self_check needs slot+1 as scratch (slot=%d, max=%d)\n",
                      (INT64)slot, (INT64)SNAPSHOT_MAX_SLOTS);
        return EFI_INVALID_PARAMETER;
    }
    UINT8 scratch = slot + 1;

    serial_printf("[SNAP] self_check slot %d: save -> load -> save(%d) -> diff\n",
                  (INT64)slot, (INT64)scratch);

    /* Pause virtual TSC for the entire round-trip — anything that
     * keys off tsc_now() (CMOS, PIT, OPL3 timer) sees the same value
     * across both saves, so its serialized state is deterministic. */
    tsc_pause_begin();
    /* §quiesce — ★그리고 **세 단계를 한 순간으로 묶는다**.  save/load 가 각자
     * 정숙을 잡아도 그 «사이» 에는 워커가 돈다.  실측(2026-08-17): 두 저장 사이에
     * 오디오 워커가 SB16 을 진행시키고(1 바이트), 콘솔 키가 PIC IRR 에 IRQ1 을
     * 세워서(off=2 가 00→02) 「lossy module」로 보고됐다 — 제품 결함이 아니라
     * **자가검사가 자기 창을 안 닫은 것**이었다.  정지자 쪽 refcount 가 이걸
     * 위해 있다(안쪽 save/load 의 begin 은 그냥 깊이만 올린다). */
    guest_quiesce_begin();

    EFI_STATUS st = snapshot_save(slot);
    if (EFI_ERROR(st)) goto out;

    st = snapshot_load(slot);
    if (EFI_ERROR(st)) goto out;

    st = snapshot_save(scratch);
    if (EFI_ERROR(st)) goto out;

    /* ---- Open both files ---- */
    char path_a[SNAPSHOT_PATH_MAX], path_b[SNAPSHOT_PATH_MAX];
    snapshot_path(path_a, slot);
    snapshot_path(path_b, scratch);

    meta_file_t *fa = NULL, *fb = NULL;
    st = meta_open(path_a, META_MODE_READ, &fa);
    if (EFI_ERROR(st)) goto out;
    st = meta_open(path_b, META_MODE_READ, &fb);
    if (EFI_ERROR(st)) { meta_close(fa); goto out; }

    /* ---- Header — compare with timestamp fields zeroed ---- */
    snapshot_header_v2_t ha, hb;
    UINTN got = 0;
    st = meta_read(fa, &ha, sizeof(ha), &got);
    if (!EFI_ERROR(st) && got == sizeof(ha))
        st = meta_read(fb, &hb, sizeof(hb), &got);
    if (EFI_ERROR(st) || got != sizeof(hb)) {
        if (!EFI_ERROR(st)) st = EFI_END_OF_FILE;
        goto close_and_out;
    }

    /* slot_id legitimately differs (we save to two distinct slots).
     * file_size depends on payload bytes (separately diffed below).
     * timestamp_tsc / save_wall_seconds differ by definition since
     * rdtsc is unaffected by tsc_pause.  saved_time_str 도 wall time
     * 진행 결과 분/초 단위로 변동 가능. */
    ha.slot_id = hb.slot_id = 0;
    ha.timestamp_tsc = hb.timestamp_tsc = 0;
    ha.save_wall_seconds = hb.save_wall_seconds = 0;
    ha.file_size = hb.file_size = 0;
    for (UINTN i = 0; i < sizeof(ha.saved_time_str); i++)
        ha.saved_time_str[i] = hb.saved_time_str[i] = 0;

    if (snap_memcmp(&ha, &hb, sizeof(ha)) != 0) {
        serial_print("[SNAP] diff header (post-mask)\n");
        /* dump first divergent byte */
        const UINT8 *pa = (const UINT8 *)&ha, *pb = (const UINT8 *)&hb;
        for (UINTN i = 0; i < sizeof(ha); i++) {
            if (pa[i] != pb[i]) {
                serial_printf("[SNAP]   first diff at hdr offset %d: %x vs %x\n",
                              (INT64)i, (UINT64)pa[i], (UINT64)pb[i]);
                break;
            }
        }
        st = EFI_COMPROMISED_DATA;
        goto close_and_out;
    }

    /* Restore real header offsets for navigating past the header. */
    /* Re-read into a fresh struct since we trashed ha/hb above. */
    st = meta_seek(fa, 0);
    if (EFI_ERROR(st)) goto close_and_out;
    st = meta_read(fa, &ha, sizeof(ha), &got);
    if (EFI_ERROR(st) || got != sizeof(ha)) {
        if (!EFI_ERROR(st)) st = EFI_END_OF_FILE;
        goto close_and_out;
    }
    st = meta_seek(fb, sizeof(hb));
    if (EFI_ERROR(st)) goto close_and_out;
    /* fa is now at offset sizeof(ha), fb same — both at hw_state start. */

    /* ---- HW state ---- */
    st = diff_file_range(fa, fb, ha.hw_state_offset,
                         ha.hw_state_size, "hw_state");
    if (EFI_ERROR(st)) goto close_and_out;

    /* ---- Device TLV stream ---- */
    st = diff_tlv_streams(fa, fb, ha.device_section_offset);
    if (EFI_ERROR(st)) goto close_and_out;

    /* ---- EPT shadow ---- */
    st = meta_seek(fa, ha.ept_shadow_offset);
    if (EFI_ERROR(st)) goto close_and_out;
    st = meta_seek(fb, ha.ept_shadow_offset);
    if (EFI_ERROR(st)) goto close_and_out;
    st = diff_file_range(fa, fb, ha.ept_shadow_offset,
                         ha.ept_shadow_size, "ept_shadow");
    if (EFI_ERROR(st)) goto close_and_out;

    /* ---- Guest RAM (RLE-encoded; total compressed size = file_size -
     *      memory_offset; we just compare to EOF on both files). ---- */
    UINT64 fa_size = meta_size(fa);
    UINT64 fb_size = meta_size(fb);
    if (fa_size != fb_size) {
        serial_printf("[SNAP] diff: file size A=%d vs B=%d\n",
                      (INT64)fa_size, (INT64)fb_size);
        st = EFI_COMPROMISED_DATA;
        goto close_and_out;
    }
    st = meta_seek(fa, ha.memory_offset);
    if (EFI_ERROR(st)) goto close_and_out;
    st = meta_seek(fb, ha.memory_offset);
    if (EFI_ERROR(st)) goto close_and_out;
    st = diff_file_range(fa, fb, ha.memory_offset,
                         fa_size - ha.memory_offset, "ram_rle");
    if (EFI_ERROR(st)) goto close_and_out;

    serial_print("[SNAP] self_check: byte-identical round-trip OK\n");
    meta_close(fa);
    meta_close(fb);
    fa = fb = NULL;

    /* ---- Guard rejection test ----
     * Overwrite the scratch slot's header with a 512 B zero page (which
     * has neither our magic nor any valid hash) and verify snapshot_load
     * refuses it.  Catches a regression where validate_header is bypassed
     * or its checks return success on garbage. */
    serial_print("[SNAP] self_check: testing header guard rejection\n");
    UINT8 *fake = io_buf;
    snap_memset(fake, 0, SNAPSHOT_HEADER_SIZE);
    st = meta_write_file(path_b, fake, SNAPSHOT_HEADER_SIZE);
    if (EFI_ERROR(st)) {
        serial_printf("[SNAP] guard setup failed: %x\n", (UINT64)st);
        goto out;
    }
    EFI_STATUS gst = snapshot_load(scratch);
    if (!EFI_ERROR(gst)) {
        serial_print("[SNAP] guard FAIL: corrupted header accepted\n");
        st = EFI_COMPROMISED_DATA;
        (void)meta_unlink(path_b);
        goto out;
    }
    serial_printf("[SNAP] guard OK: corrupted header rejected (%x)\n",
                  (UINT64)gst);
    (void)meta_unlink(path_b);
    st = EFI_SUCCESS;
    goto out;

close_and_out:
    meta_close(fa);
    meta_close(fb);
out:
    guest_quiesce_end();
    tsc_pause_end();
    if (EFI_ERROR(st))
        serial_printf("[SNAP] self_check FAILED: %x\n", (UINT64)st);
    return st;
}
