#ifndef SNAPSHOT_H
#define SNAPSHOT_H

#include <efi.h>

/* Forward decl — full type lives in fs/meta.h.  Devices that need the
 * streaming I/O path (payload exceeds the workbuf cap) include meta.h
 * directly; modules using only the buffered path don't pull it in.    */
struct meta_file;

/* ================================================================== */
/* In-app snapshot engine v2                                           */
/*                                                                     */
/* Per-device save/load via vtable.  Each device with RAM-resident     */
/* state defines a snapshot_device_ops_t and registers it at init.     */
/* snapshot_save iterates the registry, writing each device's state    */
/* as a TLV section to /SNAPSHOT/<name>.SNP in the machine folder.    */
/*                                                                     */
/* Compatibility — load is rejected on any mismatch:                   */
/*   - file magic / version                                            */
/*   - vendor backend (SVM vs VMX)                                     */
/*   - guest_ram_mb / vga_vram_mb                                      */
/*   - pci_inventory / disk_topology / cpu_feature hashes              */
/*   - per-device fingerprint (each module decides what counts)        */
/*                                                                     */
/* QEMU's own snapshot/qcow2 vmstate is unrelated to this — different  */
/* mechanism, different scope.  The fact that one works tells you      */
/* nothing about the other.                                            */
/* ================================================================== */

/* 64 가 실용 cap.  슬롯은 프로세스 안의 손잡이 — 파일은 <이름>.SNP (§snap-name).
 * ss_slots[] BSS = 64 × ~150 B = 10 KB 수준이라
 * 현 설계엔 부담 없음.  design doc §불변 "슬롯 한도 = 디스크 용량만" 의
 * 의도는 N→∞ 이지만 fixed array 로 단순 유지 — 디스크 용량이 아니라
 * 이 cap 에 먼저 부딪치는 사용자가 나타나면 다시 검토. */
#define SNAPSHOT_MAX_SLOTS 64

/* Slot 3 is reserved for ACPI S4 (Hibernate, R-PM-4).  pm_s4_enter
 * writes the snapshot here and then host_power_off; vmm_main checks for
 * this slot at boot and auto-resumes if present, deleting the slot
 * afterwards so the next cold boot is normal POST. */
#define SNAPSHOT_HIBERNATE_SLOT 3

/* §same-file-two-paths — 실제 슬롯이 아니라 «부팅 로드가 쓰는 그 파일»
 * (/SNAPSHOT/SNAPINIT.BIN) 을 가리키는 진단용 의사 슬롯.  같은 바이트를
 * 부팅 경로와 중간 로드 경로 양쪽으로 실어 대조하기 위한 것. */
#define SNAPSHOT_INIT_PSEUDO_SLOT 255

typedef struct snapshot_device_ops {
    /* Short identifier ("pic", "pit", ...) used in serial logs only. */
    const char *name;

    /* 4-byte module identifier (e.g. 'PIC ', 'PIT ').  Stored in TLV
     * header and matched at load time to dispatch to the right ops. */
    UINT32 magic;

    /* Bumped when the payload format changes within this module.      *
     * Old saves are rejected.                                          */
    UINT32 version;

    /* Returns serialized state size in bytes.  Variable size OK. */
    UINT32 (*size)(void);

    /* Returns 32-bit hash of current device CONFIG (I/O base, IRQ, MAC,
     * etc) — runtime state is excluded.  Used as a guard: load rejects
     * when current_fingerprint mismatches the saved value.  Devices    *
     * with no user-configurable config (PIC, PIT — fixed I/O) can      *
     * leave this NULL and the engine substitutes 0.                    */
    UINT32 (*fingerprint)(void);

    /* ---- Buffered path (default; for payloads ≤ workbuf cap = io_buf 64 KB) ----
     * Serialize current state to buf.  Caller guarantees size() bytes.
     * Mutually exclusive with save_stream — set one, not both.        */
    void (*save)(void *buf);

    /* Deserialize state from buf.  size = byte count saved (which may
     * differ from current size() if format expanded — module decides
     * compatibility within its own version).  Return non-success to
     * abort the entire load. */
    EFI_STATUS (*load)(const void *buf, UINT32 size);

    /* ---- Streaming path (alternative; for payloads > workbuf cap) ----
     * Engine writes the TLV header and then hands the file pointer to
     * the device.  Device may write any byte count via meta_write — the
     * engine captures the actual end-of-payload offset and patches
     * TLV.size in place, so callers using snapshot_save_pages_rle (or
     * any variable-size encoding) don't need to know the on-disk size
     * up-front.  Mutually exclusive with save/load.                     */
    EFI_STATUS (*save_stream)(struct meta_file *f);

    /* Engine reads TLV header and dispatches.  size = on-disk byte
     * count saved (post-encoding).  Device must consume exactly that
     * many bytes via meta_read before returning.                        */
    EFI_STATUS (*load_stream)(struct meta_file *f, UINT32 size);

    /* Optional — return the post-encoding byte count this device will
     * write to disk, for save progress estimation.  When NULL, the
     * engine falls back to size() (raw upper bound).  Implement only
     * when the device uses RLE or other variable-size encoding so the
     * progress bar baseline reflects actual disk write volume. */
    UINT64 (*estimate)(void);

    /* Number of bytes at the start of the payload that the round-trip
     * self-check must skip when byte-comparing two saves of the same
     * paused state.  Use sparingly — only for fields that legitimately
     * advance via something the engine cannot freeze (e.g. CMOS reads
     * raw rdtsc for wall-clock anchoring so its UI shows real time
     * during checkpoint pauses).  Default 0.                             */
    UINT32 self_check_skip_bytes;

    /* Linked-list intrusive next.  Set by snapshot_register; do not
     * touch from outside. */
    struct snapshot_device_ops *next;
} snapshot_device_ops_t;


/* ================================================================== */
/* §owned-ranges — "this GPA range's CONTENT belongs to a device       */
/* module, not to the memory image"                                    */
/* ================================================================== */
/*
 * The memory section is the guest's ADDRESS SPACE (§mem-image-is-the-guest-view),
 * so for a window whose backing the chipset can swap it carries WHAT THE GUEST
 * READS THERE — which is not always the DRAM behind it.  A PAM region set to
 * "read ROM" reads the option-ROM (all zeros where no ROM is fitted) while its
 * shadow DRAM holds live content that only the i440fx module carries.
 *
 * On our own axis the two never collide: the memory image's bytes land in a MAIN
 * hole nobody reads, and the owning module restores the real content.  On a
 * receiver that keeps both in ONE array they do collide, and whichever is applied
 * last wins.  86Box applies the memory section AFTER the device TLVs, so the
 * guest-view bytes erased the module-restored shadow — measured 2026-08-15:
 * 0xC8000-0xDFFFF (96 KB, exactly the PAM regions at attribute 0) came back all
 * zero and the guest stopped advancing.
 *
 * D4j (docs/platform/DESIGN-86BOX-SNAPSHOT.md, 2026-08-10) fixed the half where the guest
 * view IS the DRAM, by making the saver read each page from its real backing.
 * This is the other half, and it cannot be fixed the same way: there the emitted
 * bytes are CORRECT as a guest view.  What was missing is that the format never
 * said who owns the content — so the receiver had no way to know it must not
 * apply the memory image there.  Declaring it is that missing sentence, and it
 * generalises: any future receiver, in any section order, can honour it.
 *
 * Owners declare their ranges once at init (the ranges are static).            */
void snapshot_declare_owned_range(UINT64 gpa, UINT64 size, const char *owner);

/* Register a device.  Idempotent on repeated calls with the same ops. */
void snapshot_register(snapshot_device_ops_t *ops);
/* §usb-live — the device is gone (vCPU thread, never from a module's own save / load). */
void snapshot_unregister(snapshot_device_ops_t *ops);

/* Save the current VM state to slot.  Returns EFI_SUCCESS on success.
 * EFI_ABORTED 면 progress callback 이 cancel 요청 → partial 파일 자동 삭제. */
EFI_STATUS snapshot_save(UINT8 slot);

/* Save the current VM state to the reserved debug path
 * /SNAPSHOT/SNAPDBG.BIN.  Does NOT consume a user slot (UI enumeration
 * skips this file) and does NOT consume pending label/thumbnail
 * staging.  Used by the COM2 chk-cmd 'N' command to dump an ad-hoc
 * checkpoint for offline inspection (tools/snap_inspect.py). */
EFI_STATUS snapshot_save_debug(void);
EFI_STATUS snapshot_save_debug_path(const char *path);   /* sequence-numbered debug snapshot */

/* §deferred-snap — "snapshot when THAT happens", split into request + take.
 *
 * A device event worth capturing (a window getting remapped, a mode set, a
 * register front) is noticed deep inside an MMIO/PCI write handler, on the vCPU
 * thread, in the middle of a guest instruction.  Saving THERE captures a machine
 * whose CPU state has not been written back — the snapshot resumes somewhere the
 * guest never was.  So the noticing site only REQUESTS, and the save happens at
 * the next instruction boundary where the engine has already stored CPU state
 * (jit_run's tail).
 *
 * request: any thread, any context, cheap, idempotent (last reason wins).
 * take:    call only where guest CPU state is consistent; returns TRUE if it saved.
 *          Writes /SNAPSHOT/SNAPDBG.BIN and clears the request. */
void    snapshot_request_debug(const char *why);
BOOLEAN snapshot_take_pending(void);
BOOLEAN snapshot_pending(void);        /* 요청이 걸려 있나 (가져가지 않는다) */

/* RAM-backed snapshot — same byte format as the disk snapshot, serialized to
 * a caller-provided buffer (no metapartition I/O).  For the fast diff loop:
 * snapshot_save_mem two states, byte-compare the buffers.  *out_size = bytes
 * written; EFI_VOLUME_FULL if `cap` is too small.  load restores from a buffer
 * produced by save_mem. */
EFI_STATUS snapshot_save_mem(UINT8 *buf, UINT64 cap, UINT64 *out_size);
EFI_STATUS snapshot_load_mem(const UINT8 *buf, UINT64 size);
/* Zero-tolerance comparator: byte-compare two mem-snapshots (masking volatile
 * header metadata).  TRUE = equal; on mismatch logs [snapcmp] DIFF @ off /
 * section / field.  The diff oracle's comparison core. */
BOOLEAN    snapshot_mem_equal(const UINT8 *a, UINT64 sa, const UINT8 *b, UINT64 sb);

/* Progress callback — snapshot_save 가 무거운 단계 (memory section 의 큰
 * chunks) 사이마다 호출.  bytes_written 은 현재 file offset.  반환값
 * FALSE = cancel 요청 → save 가 즉시 abort + partial 파일 삭제 + return
 * EFI_ABORTED.  callback 이 NULL 이면 progress 통보 없이 동기 동작. */
typedef BOOLEAN (*snapshot_progress_cb_t)(UINT64 bytes_written, void *arg);

/* 한 번 set 된 callback 은 그대로 유지 — 매 save 시 재호출.  NULL 로 set
 * 하면 비활성화. */
void snapshot_set_progress_cb(snapshot_progress_cb_t cb, void *arg);

/* Load slot back into the VM.  On success the next vmrun resumes from
 * the saved state.  Returns EFI_INCOMPATIBLE_VERSION on guard mismatch. */
EFI_STATUS snapshot_load(UINT8 slot);

/* ★Use THESE from any thread that is not the vCPU (the UI, the host input
 * thread's hotkey dispatch).  They queue the work for the vCPU thread, which
 * performs it at a safe point with the guest genuinely stopped, and block until
 * it reports back.  Calling snapshot_load/snapshot_save directly from another
 * thread races the running guest AND issues vcpu ioctls off-thread — see the
 * commentary above the deferral queue in snapshot.c.  On the vCPU thread these
 * are just the direct call. */
EFI_STATUS snapshot_load_on_vcpu(UINT8 slot);
EFI_STATUS snapshot_save_on_vcpu(UINT8 slot);
/* A load/save waits for the vCPU's safe point — HLT waits must leave for it (§snap-progress). */
BOOLEAN    snapshot_deferred_pending(void);
/* save->load->save->diff as ONE deferred unit — the guest must not run between
 * the two saves or its own drift shows up as a lossy module. */
EFI_STATUS snapshot_self_check_on_vcpu(UINT8 slot);
EFI_STATUS snapshot_save_debug_on_vcpu(void);          /* console `snap` */

/* Called by the vCPU run loop at its safe point. */
void snapshot_service_deferred(void);

/* Load /SNAPSHOT/SNAPINIT.BIN — the experiment-defined initial state
 * baked into the metapartition by tools/make-machine-dir.sh from the
 * ini's `initial_state` key.  slot_id validation is skipped (the file
 * can be sourced from any user slot or from chk-cmd snap-debug, so
 * the embedded slot_id varies).  vc.c boot path tries this before
 * the slot 0 quick-snap auto-load, regardless of DEBUG_MODE. */
EFI_STATUS snapshot_load_initial(void);
/* TRUE while the boot autoload (snapshot_load_initial) is running — a device
 * load can gate an interactive-quick-save-only workaround on this (see the i8042
 * modifier-release injection).  FALSE for interactive UI / debug loads. */
BOOLEAN snapshot_load_is_autoload(void);
BOOLEAN    snapshot_initial_present(void);

/* TRUE once any snapshot_load has succeeded since boot — independent of
 * the entry point (auto-load at boot, hibernate resume, user-initiated
 * load via Setup/Snapshot UI, etc.).  vc.c uses this to decide whether
 * to paint the vintage POST sysconfig table: any load overwrites the
 * guest VRAM with target-time content, so painting on top would corrupt
 * it. */
BOOLEAN snapshot_load_occurred(void);

/* Whether slot file exists and parses as a valid v2 snapshot. */
BOOLEAN snapshot_slot_valid(UINT8 slot);

/* ---- Metadata peek ----------------------------------------------- *
 * Read just the 512-byte header of a slot file and parse the user-
 * facing fields.  Used by the Snapshot UI to populate the detail
 * panel without loading the full payload (which can be hundreds of
 * MB).  Slot must exist; otherwise EFI_NOT_FOUND.                    */
#define SNAPSHOT_LABEL_MAX 39   /* 39 ASCII + NUL = 40 bytes on disk */

typedef struct {
    BOOLEAN valid;                        /* magic/version match */
    BOOLEAN compatible;                   /* 게스트 HW 구성 일치 → load 가능
                                           * (호스트 재빌드는 무관 — 레이아웃을
                                           *  안 바꿨으면 그대로 load 된다) */
    UINT8   backend_id;                   /* VM_BACKEND_VMX / SVM */
    UINT64  save_wall_seconds;            /* epoch seconds, 0 = unknown */
    UINT32  guest_ram_mb;
    /* 디스플레이 모드 — vga_describe_mode() 결과 그대로.  mode_kind 가
     * VBE/VGA-gfx 면 mode_w/h 는 픽셀, Text 면 cols/rows.  옛 빌드 (kind=0,
     * 필드 zero-init) 는 mode_w/h 만 픽셀로 들고 있으므로 UI 가 fallback
     * 으로 "WxH" 만 표시. */
    UINT8   mode_kind;                    /* vga_mode_kind_t (vga_device.h) */
    UINT8   mode_bpp;                     /* bits per pixel; 0 = N/A (text) */
    UINT32  mode_w;
    UINT32  mode_h;
    char    label[SNAPSHOT_LABEL_MAX + 1];/* NUL-terminated, may be empty */
    char    saved_time_str[24];           /* "YYYY-MM-DD HH:MM:SS" or "" */
    UINT64  file_size;                    /* on-disk total */
} snapshot_metadata_t;

EFI_STATUS snapshot_peek_metadata(UINT8 slot, snapshot_metadata_t *out);

/* §pool-gen — the disk guard (DESIGN-INSTALL-LAYOUT.md §스냅샷 가드): a load is refused
 * (EFI_SECURITY_VIOLATION) when another machine or another program wrote one of the
 * hard disks after the snapshot was saved.
 *   snapshot_disk_guard_slot   would slot's load be refused?  why = which disk, who, when
 *   snapshot_force_disk_guard_once   the NEXT load skips the refusal (the user confirmed)
 *   snapshot_disk_guard_why    the last refusal's reason */
BOOLEAN     snapshot_disk_guard_slot(UINT8 slot, char *why, UINTN cap);
void        snapshot_force_disk_guard_once(void);
const char *snapshot_disk_guard_why(void);

/* Stage user-editable metadata for the next snapshot_save.  The pending
 * state is consumed (cleared) by the next save call.  If no pending
 * meta is set when save runs, the on-disk fields are zero (label="",
 * mode_kind=0 → "(unknown)"). */
void snapshot_set_pending_meta(const char *label,
                               UINT8 mode_kind, UINT8 mode_bpp,
                               UINT32 mode_w, UINT32 mode_h);

/* Update the label of an existing slot in-place — overwrites only the
 * label bytes in the on-disk header without touching the rest of the
 * file.  Used by the Rename action. */
EFI_STATUS snapshot_set_label(UINT8 slot, const char *label);

/* §snap-name — a snapshot is its file SNAPSHOT/<name>.SNP (the name = the label).  Slots are the
 * in-process handle: snapshot_scan binds them to the folder's files (Snapshot Manager entry);
 * slot 0 = QUICK.SNP · SNAPSHOT_HIBERNATE_SLOT = HIBERNATE.SNP · an unnamed slot = SNAPnnn.SNP.
 *   snapshot_name_problem  why `name` cannot be used (NULL = fine); self = the slot renamed or 0xFF
 *   snapshot_bind_new      lowest free slot bound to `name` (0xFF = no room) — then snapshot_save
 *   snapshot_unbind        a bound slot whose save failed
 *   snapshot_rename        rename the file (+ the header label) */
#define SNAPSHOT_PATH_MAX 64
void        snapshot_scan(void);
const char *snapshot_slot_name(UINT8 slot);
void        snapshot_slot_path(UINT8 slot, char *out, UINTN cap);
const char *snapshot_name_problem(const char *name, UINT8 self);
UINT8       snapshot_bind_new(const char *name);
void        snapshot_unbind(UINT8 slot);
EFI_STATUS  snapshot_rename(UINT8 slot, const char *name);

/* ---- Thumbnail ---------------------------------------------------- *
 * RGB888 packed (3 bytes/pixel) thumbnail stored at the end of each
 * snapshot payload.  설계 동결 — design doc §불변 "썸네일 = 진입 직전
 * 게스트 surface ... payload 에 박음" + "종횡비 = 저장 시점 used_rect
 * 그대로".  Caller (UI) 가 source aspect 그대로 다운스케일 후 packed
 * buffer 를 set_pending 으로 넘기며, MAX 안에 fit 하는 가변 사이즈.
 * thumb file 자체엔 letterbox padding 없음 — 위아래/좌우 검정은 표시
 * 시점에 detail box 안 fit 으로만 발생. */
#define SNAPSHOT_THUMB_MAX_W      280u
#define SNAPSHOT_THUMB_MAX_H      120u
#define SNAPSHOT_THUMB_MAX_BYTES  (SNAPSHOT_THUMB_MAX_W * SNAPSHOT_THUMB_MAX_H * 3u)

/* Stage thumbnail buffer for the next snapshot_save.  src_packed 는
 * w*h*3 byte RGB888 packed.  w/h 는 MAX 안에 들어가야.  Pending state
 * 는 next save call 로 consumed. */
void snapshot_set_pending_thumb(const void *src_packed, UINT32 w, UINT32 h);

/* Read thumbnail bytes from slot.  out_buf 는 SNAPSHOT_THUMB_MAX_BYTES
 * 이상이어야 — 실 read 사이즈는 *out_w * *out_h * 3.
 * EFI_NOT_FOUND 는 thumb 섹션 없는 (예전 빌드) snapshot. */
EFI_STATUS snapshot_peek_thumb(UINT8 slot, void *out_buf,
                               UINT32 *out_w, UINT32 *out_h);

/* Delete the slot file from the metadata partition.  No-op + success
 * when the file does not exist.  Used by the S4 wake path so the
 * hibernate slot is consumed exactly once. */
EFI_STATUS snapshot_delete(UINT8 slot);

/* Round-trip self-check: save(slot) → load(slot) → save(slot+1) → byte
 * diff under tsc_pause.  Header is compared with non-deterministic
 * fields masked (slot_id, timestamps, file_size).  Diff is reported on
 * serial.  Needs slot+1 free as scratch (EFI_INVALID_PARAMETER if not),
 * EFI_COMPROMISED_DATA on bytewise mismatch. */
EFI_STATUS snapshot_self_check(UINT8 slot);

/* Page-granular zero-page RLE helpers for use inside save_stream /
 * load_stream callbacks.  Both src and dst must be 4 KB-aligned in
 * length (total_bytes % 4096 == 0).  On-disk format: a sequence of
 *   { UINT32 zero_pages; UINT32 data_pages; UINT8 data[data_pages*4096] }
 * records covering exactly total_bytes worth of pages.  Most boot-
 * fresh regions are mostly zero, so this collapses on disk while a
 * fully-dirty region only adds 8 B/run overhead. */
EFI_STATUS snapshot_save_pages_rle(struct meta_file *f, const UINT8 *src,
                                   UINT64 total_bytes);
EFI_STATUS snapshot_load_pages_rle(struct meta_file *f, UINT8 *dst,
                                   UINT64 total_bytes);

/* Dry-run RLE: scan src and return the byte count snapshot_save_pages_rle
 * would write to disk.  Same zero-page detection, no I/O.  Used by
 * progress estimation. */
UINT64 snapshot_estimate_pages_rle(const UINT8 *src, UINT64 total_bytes);

/* Estimate total bytes the next snapshot_save will write to disk:
 * fixed header + hw_state + per-device payload (estimate() if provided,
 * else size()) + EPT shadow + guest RAM + thumbnail (if pending).  The
 * scan is dominated by guest-RAM zero-checks (~30 ms / 256 MB) — caller
 * runs it once just before snapshot_save and uses the result as the
 * progress bar baseline. */
UINT64 snapshot_estimate_save_bytes(void);

/* ================================================================== */
/* Page-source registry for cross-boot EPT rebind                      */
/*                                                                     */
/* The ept_shadow section (last in the snapshot) records the EPT       */
/* mapping as extent records of "GPA range → kind, offset, perm".      */
/* Save converts each guest_pages[idx] HPA into (kind, offset) by      */
/* finding which registered kind owns that HPA range; load resolves    */
/* (kind, offset) back to the new boot's HPA via the kind's current    */
/* base.  Each EPT-affecting host buffer registers itself once with    */
/* a 4-byte ASCII tag.                                                 */
/*                                                                     */
/* MAIN is auto-registered by the snapshot core; everything else by    */
/* its owning device.  MUST be registered before any snapshot save or  */
/* load reaches the ept_shadow section.                                */
/* ================================================================== */

typedef UINT32 ept_kind_tag_t;

#define EPT_KIND_UNMP   0x504D4E55U  /* 'UNMP' — implicit, no register */
#define EPT_KIND_MAIN   0x4E49414DU  /* 'MAIN' — guest_mem_base */
#define EPT_KIND_VGAR   0x52414756U  /* 'VGAR' — vs.memory (VGA VRAM) */
#define EPT_KIND_SBIO   0x4F494253U  /* 'SBIO' — SeaBIOS rom buffer */
#define EPT_KIND_VBIOS  0x53424756U  /* 'VGSB' — VGA option ROM */
#define EPT_KIND_VHOL   0x4C4F4856U  /* 'VHOL' — VGA legacy-window 0xFF hole */
#define EPT_KIND_VGAR1  0x31524756U  /* 'VGR1' — §dual-head card 1 (Video #2) VRAM */
#define EPT_KIND_VBIOS1 0x31534756U  /* 'VGS1' — §dual-head card 1 option ROM */

/* PAM dram region tags 'PRD0'..'PRD9','PRDA'..'PRDF' — built from
 * region index 0..15.  i440fx has 13 regions (PAM_REGION_COUNT) so
 * indices 0..12 are used; the helper below also covers a few spare
 * digits for future chipsets. */
static inline ept_kind_tag_t ept_kind_pam_dram(int region_idx)
{
    UINT8 digit = (region_idx < 10) ? (UINT8)('0' + region_idx)
                                    : (UINT8)('A' + region_idx - 10);
    return (ept_kind_tag_t)'P'
         | ((ept_kind_tag_t)'R' << 8)
         | ((ept_kind_tag_t)'D' << 16)
         | ((ept_kind_tag_t)digit << 24);
}

/* Register a host buffer covering [base_hpa, base_hpa + size_bytes).
 * Idempotent: re-registering the same tag updates base/size (used by
 * device load_stream paths that re-allocate their buffer in a new
 * boot).  Tag 0 / size 0 is invalid. */
void ept_kind_register(ept_kind_tag_t tag, UINT64 base_hpa, UINT64 size_bytes);

/* Remove a kind from the registry — used by load paths that tear down
 * a previously-registered buffer (e.g. PAM dram regions that were
 * allocated in the saver's boot but the snapshot says were not). */
void ept_kind_unregister(ept_kind_tag_t tag);

#endif /* SNAPSHOT_H */
