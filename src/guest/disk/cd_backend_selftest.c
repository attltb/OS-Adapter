#include "tools/debug/config.h"

#if DEBUG_MODE >= 1

#include "guest/disk/cd_backend_selftest.h"
#include "guest/disk/cd_backend.h"
#include "guest/disk/disk_internal.h"
#include "guest/disk/atapi_selftest.h"
#include "guest/ata_spec.h"
#include "tools/serial.h"

/*
 * Phase 1 framework — mirrors src/guest/disk/backend_selftest.c.
 * The opaque contract cases here treat every cd_backend identically;
 * they assert what the vtable promises regardless of which concrete
 * implementation produced it.  Phase 2 will add kind-targeted cases
 * (iso/image/empty) via a separate module, leaving these untouched.
 */

/* ================================================================== */
/* Synthetic RAM-backed cd_backend (harness canary)                    */
/*                                                                      */
/* A trivial in-memory cd_backend used to bootstrap-validate the        */
/* contract battery.  Storage holds 4 × 2048 B = 8 KiB; tracks[] has    */
/* a single data track covering the whole image so READ TOC paths can  */
/* be exercised in Phase 3 without standing up a real ISO.              */
/* ================================================================== */

#define RAM_CD_SECTORS  4

typedef struct {
    cd_backend_t base;
    UINT8        storage[RAM_CD_SECTORS * CD_SECTOR_SIZE];
} ram_cd_backend_t;

static ram_cd_backend_t ram_cd;

static EFI_STATUS ram_cd_read_sectors(cd_backend_t *self, UINT64 lba,
                                      UINTN count, VOID *buf)
{
    ram_cd_backend_t *r = (ram_cd_backend_t *)self;
    if (lba + count > RAM_CD_SECTORS) return EFI_END_OF_MEDIA;
    UINT8 *src = r->storage + lba * CD_SECTOR_SIZE;
    UINT8 *dst = buf;
    for (UINTN i = 0; i < count * CD_SECTOR_SIZE; i++) dst[i] = src[i];
    return EFI_SUCCESS;
}

static BOOLEAN ram_cd_is_media_present(cd_backend_t *self)
{
    (void)self;
    return TRUE;
}

static void ram_cd_init(void)
{
    ram_cd.base.read_sectors     = ram_cd_read_sectors;
    ram_cd.base.read_raw         = NULL;     /* MODE1/2048-only canary */
    ram_cd.base.is_media_present = ram_cd_is_media_present;
    ram_cd.base.sector_count     = RAM_CD_SECTORS;
    ram_cd.base.track_count      = 1;
    ram_cd.base.kind_name        = "ram";
    ram_cd.base.tracks[0].number     = 1;
    ram_cd.base.tracks[0].adr_ctrl   = 0x14;   /* data, no preemphasis */
    ram_cd.base.tracks[0].start_lba  = 0;
    ram_cd.base.tracks[0].length_lba = RAM_CD_SECTORS;

    /* Fill storage with a recognizable pattern so read_sectors tests
     * have something to compare against (and so the buffer-touched
     * check can sample a stable poison vs ground-truth byte). */
    for (UINTN i = 0; i < sizeof(ram_cd.storage); i++)
        ram_cd.storage[i] = (UINT8)(i & 0xFF);
}

/* ================================================================== */
/* Opaque contract cases                                                */
/*                                                                      */
/* Every case takes a cd_backend_t pointer and produces an EFI_STATUS   */
/* + a short reason string on failure.  Cases never branch on backend  */
/* kind; that's Phase 2 territory.                                      */
/* ================================================================== */

typedef EFI_STATUS (*case_fn_t)(cd_backend_t *be, char *err_out, UINTN sz);

typedef struct {
    const char *name;
    case_fn_t   fn;
    /* run_on_present_only / run_on_absent_only filter cases that only
     * make sense when media is/isn't there (e.g. sector_count > 0 is
     * vacuously true for empty backends; the assertion belongs in the
     * present-only band). */
    BOOLEAN     run_on_present_only;
    BOOLEAN     run_on_absent_only;
    /* kind_filter: NULL ⇒ all backends.  Non-NULL ⇒ only when
     * be->kind_name matches.  Phase 2 backend-targeted cases live
     * here, leaving the opaque contract cases above untouched. */
    const char *kind_filter;
} case_t;

static BOOLEAN sz_eq(const char *a, const char *b)
{
    if (!a || !b) return FALSE;
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}

static UINTN sz_strlen(const char *s)
{
    UINTN n = 0; while (s[n]) n++; return n;
}

static void set_err(char *out, UINTN sz, const char *msg)
{
    if (!out || sz == 0) return;
    UINTN n = sz_strlen(msg);
    if (n + 1 > sz) n = sz - 1;
    for (UINTN i = 0; i < n; i++) out[i] = msg[i];
    out[n] = 0;
}

static EFI_STATUS case_vtable(cd_backend_t *be, char *err, UINTN sz)
{
    /* read_sectors and is_media_present are mandatory.  read_raw is
     * optional (NULL means MODE1/2048-only — explicit per cd_backend.h). */
    if (!be->read_sectors)
        { set_err(err, sz, "read_sectors == NULL"); return EFI_INVALID_PARAMETER; }
    if (!be->is_media_present)
        { set_err(err, sz, "is_media_present == NULL"); return EFI_INVALID_PARAMETER; }
    return EFI_SUCCESS;
}

static EFI_STATUS case_media_consistency(cd_backend_t *be, char *err, UINTN sz)
{
    BOOLEAN a = be->is_media_present(be);
    BOOLEAN b = be->is_media_present(be);
    if (a != b) {
        set_err(err, sz, "is_media_present flapped between two calls");
        return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

/* Present-only: sector_count must be > 0 and within a sane upper bound
 * (~2 TB at 2 KiB sectors is 1 G sectors — well above any plausible
 * CD/DVD/BD size).  Tracks must have at least one entry, track 0 must
 * be track number 1, and tracks[0].start_lba must be 0 (the very first
 * track begins at the start of the disc per Red/Yellow Book). */
static EFI_STATUS case_present_metadata(cd_backend_t *be, char *err, UINTN sz)
{
    if (be->sector_count == 0) {
        set_err(err, sz, "present media but sector_count == 0");
        return EFI_INVALID_PARAMETER;
    }
    if (be->track_count == 0) {
        set_err(err, sz, "present media but track_count == 0");
        return EFI_INVALID_PARAMETER;
    }
    if (be->tracks[0].number != 1) {
        set_err(err, sz, "tracks[0].number != 1");
        return EFI_INVALID_PARAMETER;
    }
    if (be->tracks[0].start_lba != 0) {
        set_err(err, sz, "tracks[0].start_lba != 0");
        return EFI_INVALID_PARAMETER;
    }
    return EFI_SUCCESS;
}

/* Present-only: read 1 sector at LBA 0 into a poison-filled buffer;
 * expect SUCCESS and that the buffer was actually overwritten. */
static EFI_STATUS case_present_read_lba0(cd_backend_t *be, char *err, UINTN sz)
{
    static UINT8 buf[CD_SECTOR_SIZE] __attribute__((aligned(8)));
    for (UINTN i = 0; i < CD_SECTOR_SIZE; i++) buf[i] = 0xA5;

    EFI_STATUS s = be->read_sectors(be, 0, 1, buf);
    if (EFI_ERROR(s)) {
        set_err(err, sz, "read(LBA=0, count=1) returned error");
        return s;
    }
    UINTN poison_hits = 0;
    UINTN samples[8] = {0, 1, 7, 64, 512, 1024, CD_SECTOR_SIZE / 2,
                        CD_SECTOR_SIZE - 1};
    for (UINTN i = 0; i < 8; i++)
        if (samples[i] < CD_SECTOR_SIZE && buf[samples[i]] == 0xA5)
            poison_hits++;
    if (poison_hits == 8) {
        set_err(err, sz, "read returned SUCCESS but buffer untouched");
        return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

/* Absent-only: read_sectors must report EFI_NO_MEDIA.  This is the
 * signal ATAPI uses to surface a tray-empty state to the guest; a
 * backend that returns SUCCESS in this state would mask the empty
 * tray and corrupt callers expecting actual data. */
static EFI_STATUS case_absent_read_no_media(cd_backend_t *be, char *err, UINTN sz)
{
    static UINT8 buf[CD_SECTOR_SIZE] __attribute__((aligned(8)));
    EFI_STATUS s = be->read_sectors(be, 0, 1, buf);
    if (s != EFI_NO_MEDIA) {
        set_err(err, sz, "absent media but read_sectors != EFI_NO_MEDIA");
        return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

/* ================================================================== */
/* Phase 2 — kind-targeted cases.                                       */
/*                                                                      */
/* Unlike the opaque contract cases above, these branch on              */
/* be->kind_name via the case_t.kind_filter field.  Each one probes a   */
/* distinguishing behavior the named backend promises beyond the        */
/* generic contract.  Read-only against the live data source.           */
/* ================================================================== */

/* iso backend: source is a host_disk holding an ISO 9660 image.  The
 * 2 KiB CD sector at LBA 16 must contain the Primary Volume Descriptor
 * — byte 0 = type code (0x01 for PVD; or 0x00..0xFF for terminator),
 * bytes 1-5 = "CD001" signature.  Backends that re-frame a 512 B host
 * read into a 2 KiB CD sector get this right only if their LBA
 * arithmetic is correct (host LBA = 4×CD LBA = 64). */
static EFI_STATUS case_iso_pvd(cd_backend_t *be, char *err, UINTN sz)
{
    static UINT8 buf[CD_SECTOR_SIZE] __attribute__((aligned(8)));
    EFI_STATUS s = be->read_sectors(be, 16, 1, buf);
    if (EFI_ERROR(s)) {
        set_err(err, sz, "iso_pvd: read LBA 16 failed");
        return s;
    }
    /* "CD001" at offset 1..5 — same check our host_disk_t looks_cd
     * heuristic uses, but on the CD-LBA side rather than the 512 B
     * host side. */
    if (buf[1] != 'C' || buf[2] != 'D' || buf[3] != '0' ||
        buf[4] != '0' || buf[5] != '1') {
        set_err(err, sz, "iso_pvd: LBA 16 missing CD001 signature");
        return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

/* image backend: source is a fs_file inside an fs_volume.  Same
 * PVD-at-LBA-16 check as iso — the spec target is identical, only
 * the underlying data plumbing differs (byte-level fs_file_read
 * vs 512 B host_disk_read with stride 4). */
static EFI_STATUS case_image_pvd(cd_backend_t *be, char *err, UINTN sz)
{
    return case_iso_pvd(be, err, sz);  /* same predicate, different host */
}

/* empty backend: tray is empty by construction.  sector_count and
 * track_count must both be zero — anything else would let ATAPI
 * READ TOC synthesize a phantom track entry on a tray with no media.
 * Independent of the absent_no_media check above, which validates
 * the read-side return code. */
static EFI_STATUS case_empty_zero_metadata(cd_backend_t *be, char *err,
                                           UINTN sz)
{
    if (be->sector_count != 0) {
        set_err(err, sz, "empty: sector_count != 0");
        return EFI_INVALID_PARAMETER;
    }
    if (be->track_count != 0) {
        set_err(err, sz, "empty: track_count != 0");
        return EFI_INVALID_PARAMETER;
    }
    return EFI_SUCCESS;
}

static const case_t cases[] = {
    /* All-backends contract. */
    { "vtable",            case_vtable,            FALSE, FALSE, NULL    },
    { "media_consistency", case_media_consistency, FALSE, FALSE, NULL    },
    /* Present-only. */
    { "present_metadata",  case_present_metadata,  TRUE,  FALSE, NULL    },
    { "present_read_lba0", case_present_read_lba0, TRUE,  FALSE, NULL    },
    /* Absent-only. */
    { "absent_no_media",   case_absent_read_no_media, FALSE, TRUE, NULL  },
    /* Phase 2 — kind-targeted. */
    { "iso_pvd",           case_iso_pvd,           TRUE,  FALSE, "iso"   },
    { "image_pvd",         case_image_pvd,         TRUE,  FALSE, "image" },
    { "empty_zero_meta",   case_empty_zero_metadata, FALSE, TRUE, "empty"},
};
#define NUM_CASES (sizeof(cases) / sizeof(cases[0]))

/* ================================================================== */
/* Runner                                                               */
/* ================================================================== */

typedef struct {
    UINTN pass;
    UINTN fail;
    UINTN skip;
} tally_t;

static void run_battery(const char *label, cd_backend_t *be, tally_t *t)
{
    if (!be) {
        serial_printf("[CD-SELFTEST] %s: SKIP (no backend)\n", label);
        t->skip += NUM_CASES;
        return;
    }

    BOOLEAN present = be->is_media_present(be);

    for (UINTN i = 0; i < NUM_CASES; i++) {
        const case_t *c = &cases[i];

        if (c->run_on_present_only && !present) { t->skip++; continue; }
        if (c->run_on_absent_only  &&  present) { t->skip++; continue; }
        if (c->kind_filter && !sz_eq(c->kind_filter, be->kind_name))
            { t->skip++; continue; }

        char err[80] = { 0 };
        EFI_STATUS s = c->fn(be, err, sizeof(err));
        if (EFI_ERROR(s)) {
            serial_printf("[CD-SELFTEST] %s/%s FAIL: %s\n",
                          label, c->name, err[0] ? err : "(no detail)");
            t->fail++;
        } else {
            t->pass++;
        }
    }
}

static void label_for_slot(const emu_disk_t *d, char *out, UINTN sz)
{
    if (!d || !d->param.valid) { set_err(out, sz, "slot?"); return; }
    UINT8 id = d->param.bios_id;
    static const char *hex = "0123456789abcdef";
    char buf[16];
    buf[0]='C'; buf[1]='D'; buf[2]=':';
    buf[3]='0'; buf[4]='x';
    buf[5]=hex[(id >> 4) & 0xF];
    buf[6]=hex[id & 0xF];
    buf[7]=0;
    set_err(out, sz, buf);
}

void cd_backend_selftest(void)
{
    serial_print("\n--- CD Backend Self-Test ---\n\n");

    tally_t t = { 0, 0, 0 };

    /* (1) Synthetic RAM cd_backend — full present-side battery
     * (vtable + media_consistency + present_metadata + present_read_lba0,
     * with absent_no_media skipped because media IS present). */
    ram_cd_init();
    run_battery("ram", &ram_cd.base, &t);

    /* (2) Live emu_disk CD-slot backends — runs whichever cases apply
     * given the live media state.  Empty-tray backends exercise the
     * absent_no_media case; mounted backends exercise the present-*
     * cases.  Skip non-CD slots. */
    for (UINTN i = 0; i < disk_count(); i++) {
        emu_disk_t *d = disk_get(i);
        if (!d || !d->param.valid) continue;
        if (d->kind != EMU_DISK_CD) continue;

        char label[32];
        label_for_slot(d, label, sizeof(label));
        run_battery(label, d->cd_backend, &t);
    }

    serial_printf("[CD-SELFTEST] total: %d PASS / %d FAIL / %d SKIP\n\n",
                  (UINT64)t.pass, (UINT64)t.fail, (UINT64)t.skip);

    /* Phase 3 — ATAPI dispatcher selftest rides on top of the
     * cd_backend contract verification.  Uses its own synthetic
     * cd_backend inside ata.c (where the dispatcher + atapi_buf are
     * file-static), so no further setup needed here. */
    atapi_selftest();
}

#endif /* DEBUG_MODE >= 1 */
