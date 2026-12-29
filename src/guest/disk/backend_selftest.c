#include "tools/debug/config.h"

#if DEBUG_MODE >= 1

#include "guest/disk/backend_selftest.h"
#include "guest/disk/backend.h"
#include "guest/disk/disk_internal.h"
#include "guest/disk/host_disk_backend.h"
#include "tools/serial.h"

/*
 * Phase 2 framework.  See backend_selftest.h header for the contract.
 *
 * The cases here are deliberately opaque — they read only fields of
 * `disk_backend_t` itself and never branch on `kind_name`.  This is
 * what keeps the verification matrix collapsed: a passing battery
 * means the backend honors the contract, irrespective of which concrete
 * implementation it is.  Phase 3 will add scratch-fixture round-trip
 * cases per backend, but those go through a separate registration path
 * — the cases below should never need to know which backend they're
 * looking at.
 */

/* ================================================================== */
/* Synthetic RAM backend                                                */
/*                                                                      */
/* A trivial in-memory backend used to bootstrap-validate the harness.  */
/* If the framework miscounts PASS/FAIL or misreports a case, the RAM   */
/* backend — whose ops we control 100% — is the canary that catches it. */
/* Size is generous within DEBUG_MODE budget: 16 KiB = 32 sectors at    */
/* 512 B each, enough for round-trip patterns without touching alloc.   */
/* ================================================================== */

#define RAM_BE_SECTORS  32
#define RAM_BE_BSIZE    512

typedef struct {
    disk_backend_t base;
    UINT8          storage[RAM_BE_SECTORS * RAM_BE_BSIZE];
} ram_backend_t;

static ram_backend_t ram_be;

static EFI_STATUS ram_read(disk_backend_t *be, UINT64 lba,
                           UINTN count, void *buf)
{
    ram_backend_t *r = (ram_backend_t *)be;
    if (lba + count > RAM_BE_SECTORS) return EFI_END_OF_MEDIA;
    UINT8 *src = r->storage + lba * RAM_BE_BSIZE;
    UINT8 *dst = buf;
    for (UINTN i = 0; i < count * RAM_BE_BSIZE; i++) dst[i] = src[i];
    return EFI_SUCCESS;
}

static EFI_STATUS ram_write(disk_backend_t *be, UINT64 lba,
                            UINTN count, const void *buf)
{
    ram_backend_t *r = (ram_backend_t *)be;
    if (lba + count > RAM_BE_SECTORS) return EFI_END_OF_MEDIA;
    UINT8 *dst = r->storage + lba * RAM_BE_BSIZE;
    const UINT8 *src = buf;
    for (UINTN i = 0; i < count * RAM_BE_BSIZE; i++) dst[i] = src[i];
    return EFI_SUCCESS;
}

static void ram_backend_init(void)
{
    ram_be.base.read_sectors  = ram_read;
    ram_be.base.write_sectors = ram_write;
    ram_be.base.total_sectors = RAM_BE_SECTORS;
    ram_be.base.block_size    = RAM_BE_BSIZE;
    ram_be.base.is_writable   = TRUE;
    ram_be.base.kind_name     = "ram";
    for (UINTN i = 0; i < sizeof(ram_be.storage); i++)
        ram_be.storage[i] = 0;
}

/* ================================================================== */
/* Case battery                                                         */
/*                                                                      */
/* Each case returns EFI_SUCCESS on PASS, anything else on FAIL.  The   */
/* `err_out` buffer carries a short human reason on FAIL (NUL-terminated  */
/* English, ≤ 80 chars).  Cases assume `be` is non-NULL — the runner    */
/* short-circuits on a NULL backend.                                    */
/* ================================================================== */

typedef EFI_STATUS (*case_fn_t)(disk_backend_t *be, char *err_out, UINTN sz);

typedef struct {
    const char *name;
    case_fn_t   fn;
    /* run_on_writable_only: skip when is_writable is FALSE.            */
    /* run_on_readonly_only: skip when is_writable is TRUE.             */
    /* destructive: skip when caller passed read_only=TRUE.             */
    /* kind_filter: NULL ⇒ applies to every backend (the Phase 2        */
    /*              opaque contract cases).  Non-NULL ⇒ applies only    */
    /*              when be->kind_name equals this string (the Phase 3  */
    /*              backend-targeted cases — kind-aware on purpose).    */
    BOOLEAN     run_on_writable_only;
    BOOLEAN     run_on_readonly_only;
    BOOLEAN     destructive;
    const char *kind_filter;
} case_t;

static UINTN sz_strlen(const char *s)
{
    UINTN n = 0; while (s[n]) n++; return n;
}

static BOOLEAN sz_eq(const char *a, const char *b)
{
    if (!a || !b) return FALSE;
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}

static void set_err(char *out, UINTN sz, const char *msg)
{
    if (!out || sz == 0) return;
    UINTN n = sz_strlen(msg);
    if (n + 1 > sz) n = sz - 1;
    for (UINTN i = 0; i < n; i++) out[i] = msg[i];
    out[n] = 0;
}

static EFI_STATUS case_vtable(disk_backend_t *be, char *err, UINTN sz)
{
    if (!be->read_sectors)  { set_err(err, sz, "read_sectors == NULL");  return EFI_INVALID_PARAMETER; }
    if (!be->write_sectors) { set_err(err, sz, "write_sectors == NULL"); return EFI_INVALID_PARAMETER; }
    return EFI_SUCCESS;
}

static EFI_STATUS case_meta(disk_backend_t *be, char *err, UINTN sz)
{
    if (!be->kind_name || !be->kind_name[0]) {
        set_err(err, sz, "kind_name unset"); return EFI_INVALID_PARAMETER;
    }
    if (be->total_sectors == 0) {
        set_err(err, sz, "total_sectors == 0"); return EFI_INVALID_PARAMETER;
    }
    UINT16 bs = be->block_size;
    /* Powers of 2 in [512, 4096] — covers floppy/HDD (512) and ATAPI
     * CD-ROM (2048).  4096 reserved for future native 4K-sector media. */
    if (bs != 512 && bs != 1024 && bs != 2048 && bs != 4096) {
        set_err(err, sz, "block_size not in {512,1024,2048,4096}");
        return EFI_INVALID_PARAMETER;
    }
    return EFI_SUCCESS;
}

/* Read 1 sector at LBA 0 into a poison-filled buffer; expect SUCCESS
 * and that the buffer was actually touched.  A backend that returns
 * SUCCESS without writing the buffer would silently corrupt callers,
 * so we sample a few offsets for the poison marker. */
static EFI_STATUS case_read_lba0(disk_backend_t *be, char *err, UINTN sz)
{
    static UINT8 buf[4096] __attribute__((aligned(8)));
    UINTN n = be->block_size;
    for (UINTN i = 0; i < n; i++) buf[i] = 0xA5;

    EFI_STATUS s = be->read_sectors(be, 0, 1, buf);
    if (EFI_ERROR(s)) {
        set_err(err, sz, "read(LBA=0, count=1) returned error");
        return s;
    }

    /* Buffer must have been overwritten somewhere.  Probability of a
     * genuine read producing all-0xA5 across 8 sample offsets is ~0. */
    UINTN poison_hits = 0;
    UINTN samples[8] = {0, 1, 7, 64, 128, 200, n / 2, n - 1};
    for (UINTN i = 0; i < 8; i++)
        if (samples[i] < n && buf[samples[i]] == 0xA5) poison_hits++;
    if (poison_hits == 8) {
        set_err(err, sz, "read returned SUCCESS but buffer untouched");
        return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

/* For backends declaring is_writable=FALSE: a write must reject with
 * EFI_WRITE_PROTECTED — that's the signal guests use to surface the
 * write-protect notch.  No buffer side-effects asserted. */
static EFI_STATUS case_write_protected(disk_backend_t *be, char *err, UINTN sz)
{
    static UINT8 buf[4096] __attribute__((aligned(8)));
    UINTN n = be->block_size;
    for (UINTN i = 0; i < n; i++) buf[i] = 0x5A;

    EFI_STATUS s = be->write_sectors(be, 0, 1, buf);
    if (s != EFI_WRITE_PROTECTED) {
        set_err(err, sz, "write returned !=EFI_WRITE_PROTECTED on RO backend");
        return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

/* For backends declaring is_writable=TRUE on a CONTROLLED fixture
 * (currently only the RAM backend in Phase 2): write a unique pattern
 * at LBA 0, read it back, compare, then restore the original content.
 * Live backends never enter this case (the runner skips destructive
 * cases on them). */
static EFI_STATUS case_roundtrip(disk_backend_t *be, char *err, UINTN sz)
{
    static UINT8 orig[4096] __attribute__((aligned(8)));
    static UINT8 patt[4096] __attribute__((aligned(8)));
    static UINT8 back[4096] __attribute__((aligned(8)));
    UINTN n = be->block_size;

    EFI_STATUS s = be->read_sectors(be, 0, 1, orig);
    if (EFI_ERROR(s)) { set_err(err, sz, "roundtrip: pre-read failed"); return s; }

    for (UINTN i = 0; i < n; i++)
        patt[i] = (UINT8)((i * 31u + 7u) ^ 0xC3);

    s = be->write_sectors(be, 0, 1, patt);
    if (EFI_ERROR(s)) { set_err(err, sz, "roundtrip: write failed"); return s; }

    s = be->read_sectors(be, 0, 1, back);
    if (EFI_ERROR(s)) {
        /* Best-effort restore before bailing. */
        be->write_sectors(be, 0, 1, orig);
        set_err(err, sz, "roundtrip: post-read failed");
        return s;
    }

    for (UINTN i = 0; i < n; i++) {
        if (back[i] != patt[i]) {
            be->write_sectors(be, 0, 1, orig);
            set_err(err, sz, "roundtrip: read-back mismatch");
            return EFI_DEVICE_ERROR;
        }
    }

    /* Restore. */
    s = be->write_sectors(be, 0, 1, orig);
    if (EFI_ERROR(s)) {
        set_err(err, sz, "roundtrip: restore-write failed");
        return s;
    }
    return EFI_SUCCESS;
}

/* ================================================================== */
/* Phase 3 — backend-targeted cases.                                    */
/*                                                                      */
/* Unlike the opaque contract cases above, these branch on kind_name    */
/* via the case_t.kind_filter field.  Each one checks a specific        */
/* behavioral promise the backend makes beyond the generic contract.    */
/* Read-only by construction — no scratch fixtures are wired up yet     */
/* (synthetic instance creation per backend is deferred work).          */
/* ================================================================== */

/* image_disk's documented past-EOF behavior: short reads zero-pad the  */
/* remainder and return SUCCESS.  Real floppy/HDD media return garbage  */
/* past the medium edge but guests treat zeros as benign here — geometry */
/* probes are the only callers that read past the medium.  This case    */
/* asserts the policy is intact (a future refactor that returns         */
/* END_OF_MEDIA instead would surprise the geometry path).              */
static EFI_STATUS case_image_eof_pad(disk_backend_t *be, char *err, UINTN sz)
{
    static UINT8 buf[4096] __attribute__((aligned(8)));
    UINTN n = be->block_size;

    /* Poison the buffer so a partial / unwritten case is visible. */
    for (UINTN i = 0; i < n; i++) buf[i] = 0xC7;

    EFI_STATUS s = be->read_sectors(be, be->total_sectors, 1, buf);
    if (EFI_ERROR(s)) {
        set_err(err, sz, "image_eof_pad: read past EOF returned error");
        return s;
    }
    /* Every byte must be zero — full zero-pad, not partial. */
    for (UINTN i = 0; i < n; i++) {
        if (buf[i] != 0) {
            set_err(err, sz, "image_eof_pad: byte past EOF not zero");
            return EFI_DEVICE_ERROR;
        }
    }
    return EFI_SUCCESS;
}

static const case_t cases[] = {
    /* Phase 2 — opaque contract (every backend). */
    { "vtable",         case_vtable,         FALSE, FALSE, FALSE, NULL      },
    { "meta",           case_meta,           FALSE, FALSE, FALSE, NULL      },
    { "read_lba0",      case_read_lba0,      FALSE, FALSE, FALSE, NULL      },
    { "write_protected",case_write_protected,FALSE, TRUE,  FALSE, NULL      },
    { "roundtrip",      case_roundtrip,      TRUE,  FALSE, TRUE,  NULL      },

    /* Phase 3 — kind-targeted.  Apply only to backends whose kind_name */
    /* matches; everything else skips silently.                         */
    { "image_eof_pad",  case_image_eof_pad,  FALSE, FALSE, FALSE, "image"   },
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

static void run_battery(const char *label, disk_backend_t *be,
                        BOOLEAN read_only, tally_t *t)
{
    if (!be) {
        serial_printf("[BE-SELFTEST] %s: SKIP (no backend)\n", label);
        t->skip += NUM_CASES;
        return;
    }

    for (UINTN i = 0; i < NUM_CASES; i++) {
        const case_t *c = &cases[i];

        if (c->destructive && read_only)              { t->skip++; continue; }
        if (c->run_on_writable_only && !be->is_writable) { t->skip++; continue; }
        if (c->run_on_readonly_only &&  be->is_writable) { t->skip++; continue; }
        if (c->kind_filter && !sz_eq(c->kind_filter, be->kind_name))
            { t->skip++; continue; }

        char err[80] = { 0 };
        EFI_STATUS s = c->fn(be, err, sizeof(err));
        if (EFI_ERROR(s)) {
            serial_printf("[BE-SELFTEST] %s/%s FAIL: %s\n",
                          label, c->name, err[0] ? err : "(no detail)");
            t->fail++;
        } else {
            t->pass++;
        }
    }
}

/* Friendly label: "<kind>:<bios-id-hex>" for a live slot, "ram" for
 * the synthetic baseline.  Two digits of bios_id keeps the column
 * stable in the log. */
static void label_for_slot(const emu_disk_t *d, char *out, UINTN sz)
{
    if (!d || !d->param.valid) { set_err(out, sz, "slot?"); return; }
    UINT8 id = d->param.bios_id;
    char buf[16];
    const char *kind = "??";
    switch (d->kind) {
    case EMU_DISK_FDD: kind = "FDD"; break;
    case EMU_DISK_HDD: kind = "HDD"; break;
    case EMU_DISK_CD:  kind = "CD";  break;
    default: break;
    }
    static const char *hex = "0123456789abcdef";
    buf[0] = kind[0]; buf[1] = kind[1]; buf[2] = (kind[2] ? kind[2] : 0);
    UINTN k = (kind[2] ? 3 : 2);
    buf[k++] = ':';
    buf[k++] = '0';
    buf[k++] = 'x';
    buf[k++] = hex[(id >> 4) & 0xF];
    buf[k++] = hex[id & 0xF];
    buf[k]   = 0;
    set_err(out, sz, buf);
}

/* Returns the backend currently bound to `d`, or NULL if the slot is
 * empty.  Mirrors disk.c's static select_backend() but lives here so
 * the selftest doesn't pull disk.c's dispatch into its include graph
 * any deeper than backend.h.  CD slots intentionally return NULL —
 * cd_backend_t is a separate contract (ATAPI PACKET, 2048 B sectors,
 * is_media_present hook) and not part of the disk_backend_t verification
 * scope; ATAPI gets its own self-test if/when it grows one. */
static disk_backend_t *backend_of(emu_disk_t *d)
{
    if (!d) return NULL;
    if (d->image_drive)   return image_disk_as_backend(d->image_drive);
    if (d->host)          return host_disk_as_backend(d->host);
    return NULL;
}

void disk_backend_selftest(void)
{
    serial_print("\n--- Disk Backend Self-Test ---\n\n");

    tally_t t = { 0, 0, 0 };

    /* (1) Synthetic RAM backend — full battery including round-trip. */
    ram_backend_init();
    run_battery("ram", &ram_be.base, /*read_only=*/FALSE, &t);

    /* (2) Live emu_disk backends — read-only checks (Phase 3 will add
     *     per-backend scratch round-trip).  Skip CD slots: ATAPI is a
     *     separate contract. */
    for (UINTN i = 0; i < disk_count(); i++) {
        emu_disk_t *d = disk_get(i);
        if (!d || !d->param.valid) continue;
        if (d->kind == EMU_DISK_CD) continue;
        disk_backend_t *be = backend_of(d);
        if (!be) continue;          /* unbound slot — nothing to test */

        char label[32];
        label_for_slot(d, label, sizeof(label));
        run_battery(label, be, /*read_only=*/TRUE, &t);
    }

    serial_printf("[BE-SELFTEST] total: %d PASS / %d FAIL / %d SKIP\n\n",
                  (UINT64)t.pass, (UINT64)t.fail, (UINT64)t.skip);
}

#endif /* DEBUG_MODE >= 1 */
