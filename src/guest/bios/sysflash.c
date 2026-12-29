/*
 * SST 29EE010 system BIOS flash — see sysflash.h for what the guest does and
 * why we need it.
 */

#include "guest/bios/sysflash.h"
#include "tools/gtime.h"   /* G — guest-visible time (DESIGN-PACER §9) */
#include "tools/serial.h"
#include "tools/tsc.h"
#include "fs/meta.h"

/* ================================================================== */
/* Part parameters (SST 29EE010, 1 Mbit)                               */
/* ================================================================== */

#define SF_SIZE        0x20000u    /* 128 KB                                  */
#define SF_PAGE        128u        /* page-write granularity                  */
#define SF_ADDR_MASK   0x7FFFu     /* command cycles decode A0-A14 only       */
#define SF_UNLOCK_A    0x5555u
#define SF_UNLOCK_B    0x2AAAu

#define SF_MANUFACTURER 0xBF       /* SST                                     */
#define SF_DEVICE_ID    0x07       /* 29EE010                                 */

/* JEDEC commands (6th/3rd bus cycle) */
#define SF_CMD_ERASE        0x80
#define SF_CMD_SET_ID       0x90
#define SF_CMD_BYTE_PROGRAM 0xA0
#define SF_CMD_CLEAR_ID     0xF0
#define SF_CMD_CHIP_ERASE   0x10
#define SF_CMD_SDP_DISABLE  0x20

/* The two guest windows the part decodes on.  The low one is the legacy
 * shadow window the chipset routes through PAM; the high one is where 32-bit
 * POST code addresses it (and where this BIOS's flash writer actually goes). */
#define SF_LOW_BASE    0xE0000u
#define SF_HIGH_BASE   0xFFFE0000u

/* Write-back settle, in RTC seconds.  Same shape and same reasoning as the CMOS
 * battery: the BIOS programs page after page in a burst, so waiting for quiet
 * collapses the whole ESCD+DMI update into one 128 KB META write instead of one
 * per page. */
#define SF_FLUSH_SETTLE_SECS 2

/* Page-load window, in microseconds.  The part starts the internal page-write
 * cycle when no further byte arrives within this long — SST calls it t_BLC and
 * the reference uses 210 us (86Box mem/sst_flash.c: timer_on_auto(...,210.0)).
 * ★This is a TIMEOUT, not a heuristic, and modelling it is what keeps the next
 * JEDEC command sequence from being eaten as page data — see sf_page_expire. */
#define SF_PAGE_LOAD_US  210u

#define SF_META_PATH   "/SYSFLASH.BIN"
#define SF_MAGIC       0x414C4653u   /* 'SFLA' */
#define SF_VERSION     1

typedef struct __attribute__((packed)) {
    UINT32 magic;
    UINT16 version;
    UINT16 reserved0;
    UINT32 rom_fingerprint;  /* of the PRISTINE image — see sysflash_load_from_disk */
    UINT32 size;
    UINT8  reserved[496];
    UINT8  array[SF_SIZE];
} sysflash_file_t;

_Static_assert(sizeof(sysflash_file_t) == 512 + SF_SIZE, "sysflash file layout");

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

static UINT8  *sf_array;          /* live array = the guest-visible ROM bytes */
static UINT32  sf_size;
static BOOLEAN sf_present;
static UINT32  sf_rom_fingerprint;  /* of the pristine image, for the save file */

/* Command state machine.  Mirrors 86Box's sst_flash.c numbering so the two can
 * be compared line by line:
 *   0 idle → 1 (AA seen) → 2 (55 seen) → command
 *   3/4/5 are the second unlock triple of a two-cycle command (erase)
 *   6 = page-load armed, 7 = page-load running                              */
static int     sf_cmd_state;
static BOOLEAN sf_id_mode;
static BOOLEAN sf_sdp = TRUE;     /* software data protection; boards ship enabled */

static UINT8   sf_page_buf[SF_PAGE];
static UINT8   sf_page_dirty[SF_PAGE];
static UINT32  sf_page_bytes;
static UINT32  sf_last_addr;
static UINT32  sf_page_base;      /* fixed by the FIRST byte of the load */
static UINT64  sf_page_deadline;   /* virtual-TSC instant the page window shuts; 0 = shut */

/* Pristine copy of the ROM, taken at init.  ★Its only job is the save-time
 * report below: "what does the guest-visible BIOS image no longer share with
 * the ROM it booted from?"  An ESCD/DMI delta is the normal answer; anything
 * else means a write landed in the body, which the boot block will read as a
 * checksum error on the NEXT boot — and that failure is a boot too late to
 * diagnose.  Costs one 128 KB buffer on a machine that already carries the
 * ROM twice. */
static UINT8   sf_pristine[SF_SIZE];
static BOOLEAN sf_pristine_valid;

static BOOLEAN sf_dirty;
static UINT8   sf_flush_settle;

/* ================================================================== */
/* Address decode                                                      */
/* ================================================================== */

/* Guest physical → chip offset.  Returns FALSE when the address is outside
 * both windows. */
static BOOLEAN sf_decode(UINT32 gpa, UINT32 *off)
{
    if (gpa >= SF_LOW_BASE && gpa < SF_LOW_BASE + SF_SIZE) {
        *off = gpa - SF_LOW_BASE;
        return TRUE;
    }
    if (gpa >= SF_HIGH_BASE) {          /* runs to the top of 32-bit space */
        *off = gpa - SF_HIGH_BASE;
        return (*off < SF_SIZE);
    }
    return FALSE;
}

/* ================================================================== */
/* Page buffer                                                         */
/* ================================================================== */

static void sf_page_reset(void)
{
    for (UINT32 i = 0; i < SF_PAGE; i++) {
        sf_page_buf[i]   = 0xFF;
        sf_page_dirty[i] = 0;
    }
    sf_page_bytes = 0;
    sf_last_addr  = 0xFFFFFFFFu;
    sf_page_base  = 0xFFFFFFFFu;
    sf_page_deadline = 0;
}

/* Commit the loaded page.  A 29-series part has no separate erase: the page
 * write replaces the addressed 128-byte page, and only the bytes the host
 * actually drove are programmed. */
static void sf_page_commit(void)
{
    if (sf_page_base != 0xFFFFFFFFu) {
        UINT32 base = sf_page_base;
        BOOLEAN changed = FALSE;
        for (UINT32 i = 0; i < SF_PAGE; i++) {
            if (!sf_page_dirty[i]) continue;
            UINT32 a = base + i;
            if (a >= sf_size) continue;
            if (sf_array[a] != sf_page_buf[i]) {
                sf_array[a] = sf_page_buf[i];
                sf_dirty    = TRUE; changed = TRUE;
                sf_flush_settle = SF_FLUSH_SETTLE_SECS;
            }
        }
        /* ★§remap-flush 의 같은 규칙 (2026-09-17): 플래시 바이트가 바뀌면 그 위에 «번역해 둔 것» 은
         *   죽는다.  플래시 별칭(0xFFFE0000~)은 RAM 위라 SMC 스탬프 라인이 없고, JIT 은 그 코드를
         *   «스탬프 없이» 캐시한다(`sysflash_covers`, jit.c 히트 경로) — 그래서 바이트가 바뀌는
         *   유일한 자리인 여기서 epoch 를 올린다 (O(1), 프로그래밍은 드물다). */
        if (changed) { extern void dcache_flush(void); dcache_flush(); }
    }
    sf_page_reset();
    sf_cmd_state = 0;
}

static void sf_buf_write(UINT32 off, UINT8 val)
{
    /* ★THE PAGE IS FIXED BY ITS FIRST BYTE.  The part latches A7-A16 when the
     * load starts and the datasheet requires them to stay put for the rest of
     * it; a byte addressed outside that page is not part of this page write.
     *
     * We used to take the LAST address as the base (the reference does, and it
     * gets away with it because its 210 us timer closes the window before
     * anything else can write).  Measured 2026-08-16: this BIOS's POST walks
     * the whole part in 2 KB steps writing 4 bytes at each block's +0xA0, all
     * of it inside one still-open load.  With a moving base the 128th byte
     * committed the collected slots at whatever page came last — four bytes of
     * the BIOS body at 0x078A0, which the boot block then read as a checksum
     * error on the NEXT boot. */
    if (sf_page_base == 0xFFFFFFFFu)
        sf_page_base = off & ~(SF_PAGE - 1);
    else if ((off & ~(SF_PAGE - 1)) != sf_page_base)
        return;                        /* not this page — the part ignores it */

    sf_page_buf[off & (SF_PAGE - 1)]   = val;
    sf_page_dirty[off & (SF_PAGE - 1)] = 1;
    sf_last_addr = off;
    if (++sf_page_bytes >= SF_PAGE) {
        sf_page_commit();               /* full page — the part starts writing at once */
        return;
    }
    /* Re-arm the load window for every byte, exactly as the part re-triggers
     * t_BLC on each falling WE#. */
    sf_page_deadline = tsc_per_us ? (guest_now() + (UINT64)SF_PAGE_LOAD_US * tsc_per_us)
                                  : 0;
}

/* Shut the page-load window if the part would have shut it by now.
 *
 * ★Evaluated LAZILY, at every access, instead of from a timer: the only thing
 * that can observe the window is the next guest access, and the guest's own
 * clock is the one that has to be measured against (tsc_now is the paused-time
 * aware virtual TSC, so a debugger pause does not close the window).
 *
 * ★WHY THIS EXISTS AT ALL — measured 2026-08-16.  Without it, the window stayed
 * open across the gap in which the BIOS polls for the page-write to finish, and
 * the NEXT sequence's unlock cycles were loaded as page data: 0xAA landed in the
 * array at chip 0x15555, the three command bytes inflated the byte count so the
 * page committed three bytes early, and the tail of the ESCD block was dropped.
 * On the real part that gap is milliseconds — thousands of times t_BLC — so the
 * window is always shut before the next command arrives. */
/* ESCD + DMI live in the last 8 KB of this part; the BIOS rewrites them on
 * every POST and that is expected.  A run outside it is not. */
#define SF_ESCD_LO  0x1C000u
#define SF_ESCD_HI  0x1E000u

static void sf_report_delta(void)
{
    if (!sf_pristine_valid) return;
    UINT32 i = 0, runs = 0, bad = 0;
    while (i < sf_size) {
        if (sf_array[i] == sf_pristine[i]) { i++; continue; }
        UINT32 a = i;
        while (i < sf_size && sf_array[i] != sf_pristine[i]) i++;
        runs++;
        BOOLEAN escd = (a >= SF_ESCD_LO && i <= SF_ESCD_HI);
        if (!escd) bad++;
        serial_printf("[FLASH] delta %a %x-%x (%d B)\n",
                      escd ? "escd" : "★BODY", (UINT64)a, (UINT64)(i - 1),
                      (INT64)(i - a));
    }
    if (bad)
        serial_printf("[FLASH] ★ %d run(s) outside ESCD — the next boot will fail "
                      "the BIOS checksum\n", (INT64)bad);
    else if (runs == 0)
        serial_print("[FLASH] image still identical to the ROM\n");
}

static void sf_page_expire(void)
{
    if (!sf_page_deadline) return;
    if (guest_now() < sf_page_deadline) return;
    sf_page_commit();
}

/* ================================================================== */
/* Command decode                                                      */
/* ================================================================== */

static void sf_command(UINT32 off, UINT8 val)
{
    if (sf_cmd_state == 5) {
        /* 6th bus cycle — the two-triple commands. */
        switch (val) {
        case SF_CMD_CHIP_ERASE:
            for (UINT32 i = 0; i < sf_size; i++) sf_array[i] = 0xFF;
            sf_dirty = TRUE;
            sf_flush_settle = SF_FLUSH_SETTLE_SECS;
            break;
        case SF_CMD_SDP_DISABLE:
            sf_sdp = FALSE;
            break;
        default:
            break;
        }
        sf_cmd_state = 0;
        return;
    }

    switch (val) {
    case SF_CMD_ERASE:
        sf_cmd_state = 3;               /* expect the second unlock triple */
        return;
    case SF_CMD_SET_ID:
        sf_id_mode   = TRUE;
        sf_cmd_state = 0;
        return;
    case SF_CMD_BYTE_PROGRAM:
        /* Page load.  Programming re-arms software data protection — that is
         * what makes a stray write after this sequence harmless.
         *
         * ★The ARMED state has to lapse as well, not just the loading one.  The
         * part waits t_BLC for the first byte and then goes back to read mode;
         * if we leave it armed forever, the next unrelated write into the
         * window becomes "the first byte" of a page that was never started.
         * Measured 2026-08-16: that is how 0xAA from the following unlock cycle
         * ended up programmed at chip 0x15555. */
        sf_sdp = TRUE;
        sf_page_reset();
        sf_cmd_state = 6;
        sf_page_deadline = tsc_per_us ? (guest_now() + (UINT64)SF_PAGE_LOAD_US * tsc_per_us)
                                      : 0;
        return;
    case SF_CMD_CLEAR_ID:
        sf_id_mode   = FALSE;
        sf_cmd_state = 0;
        return;
    default:
        sf_cmd_state = 0;
        (void)off;
        return;
    }
}

/* ================================================================== */
/* Public access entry points                                          */
/* ================================================================== */

/* «이 gpa 가 플래시 백업인가» — JIT 블록 캐시가 «스탬프 없는 캐시» 자격을 묻는다 (jit.c). */
BOOLEAN sysflash_covers(UINT32 gpa)
{
    UINT32 off;
    return sf_present && sf_decode(gpa, &off);
}

BOOLEAN sysflash_write(UINT32 gpa, UINT8 val)
{
    UINT32 off;
    if (!sf_present || !sf_decode(gpa, &off))
        return FALSE;

    sf_page_expire();

    switch (sf_cmd_state) {
    case 0:
    case 3:
        /* 1st / 4th bus cycle. */
        if ((off & SF_ADDR_MASK) == SF_UNLOCK_A && val == 0xAA) {
            sf_cmd_state++;
        } else if (!sf_sdp && sf_cmd_state == 0) {
            /* Protection disabled: an ordinary write starts a page load. */
            sf_page_reset();
            sf_cmd_state = 7;
            sf_buf_write(off, val);
        } else {
            sf_cmd_state = 0;
        }
        break;

    case 1:
    case 4:
        /* 2nd / 5th bus cycle. */
        sf_cmd_state = ((off & SF_ADDR_MASK) == SF_UNLOCK_B && val == 0x55)
                     ? sf_cmd_state + 1 : 0;
        break;

    case 2:
    case 5:
        /* 3rd / 6th bus cycle — the command itself. */
        if ((off & SF_ADDR_MASK) == SF_UNLOCK_A)
            sf_command(off, val);
        else
            sf_cmd_state = 0;
        break;

    case 6:
        sf_cmd_state = 7;
        sf_buf_write(off, val);
        break;

    case 7:
        /* Page-load running.  Every byte goes into the buffer at `off & 127`
         * and the page base comes from the LAST address loaded — the same rule
         * the reference uses (86Box sst_buf_write / sst_page_write).
         *
         * ★There is deliberately no "is this the same page?" test here.  One was
         * added on 2026-08-04 as a stand-in for the missing t_BLC timeout, and
         * it is the wrong shape: the datasheet's window is closed by TIME, not
         * by an address, and using the address both dropped bytes the guest had
         * legitimately written (an ESCD block that is not a multiple of 128 ends
         * mid-page) and left the window open across the gap where the real part
         * would have shut it.  sf_page_expire() is that timeout. */
        sf_buf_write(off, val);
        break;

    default:
        sf_cmd_state = 0;
        break;
    }
    return TRUE;
}

BOOLEAN sysflash_read(UINT32 gpa, UINT8 *out)
{
    UINT32 off;
    if (!sf_present || !sf_decode(gpa, &off))
        return FALSE;

    /* A read is how the BIOS waits out the page-write cycle (DATA# polling), so
     * it is also a place the window can shut. */
    sf_page_expire();

    if (!sf_id_mode)
        return FALSE;

    if ((off & 0xFFFFu) == 0)      *out = SF_MANUFACTURER;
    else if ((off & 0xFFFFu) == 1) *out = SF_DEVICE_ID;
    else                           return FALSE;
    return TRUE;
}

/* ================================================================== */
/* Persistence                                                         */
/* ================================================================== */

/* FNV-1a over the pristine image.  Only used to refuse a save file that belongs
 * to a different BIOS — a saved ESCD pasted onto another ROM would be worse than
 * no ESCD at all, and the same "key the asset to the ROM" rule the CMOS seed
 * follows (resources/nvram/README.md). */
static UINT32 sf_fingerprint(const UINT8 *p, UINT32 n)
{
    UINT32 h = 2166136261u;
    for (UINT32 i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

void sysflash_init(UINT8 *array, UINT32 size)
{
    sf_array   = array;
    sf_size    = (size < SF_SIZE) ? size : SF_SIZE;
    sf_present = (array != NULL && sf_size == SF_SIZE);
    sf_id_mode = FALSE;
    sf_sdp     = TRUE;
    sf_dirty   = FALSE;
    sf_flush_settle = 0;
    /* Snapshot the ROM before the guest can touch it — sf_report_delta's baseline. */
    if (size <= SF_SIZE) {
        for (UINT32 i = 0; i < size; i++) sf_pristine[i] = array[i];
        sf_pristine_valid = TRUE;
    }
    sf_cmd_state = 0;
    sf_page_reset();

    if (!sf_present) {
        serial_printf("[FLASH] not present (array=%x size=%d)\n",
                      (UINT64)(UINTN)array, (UINT64)size);
        return;
    }

    sf_rom_fingerprint = sf_fingerprint(sf_array, sf_size);
    serial_printf("[FLASH] SST 29EE010 at 0xE0000 + 0xFFFE0000 "
                  "(128KB, rom fp %x)\n", (UINT64)sf_rom_fingerprint);
}

BOOLEAN sysflash_load_from_disk(void)
{
    if (!sf_present || !meta_is_mounted())
        return FALSE;

    static sysflash_file_t f __attribute__((aligned(512)));
    UINTN n = 0;
    EFI_STATUS st = meta_read_file(SF_META_PATH, &f, sizeof(f), &n);
    if (st == EFI_NOT_FOUND) {
        serial_print("[FLASH] no saved image (first boot on this disk)\n");
        return FALSE;
    }
    if (EFI_ERROR(st) || n != sizeof(f)) {
        serial_printf("[FLASH] saved image unusable (st=%x size=%d) — keeping ROM\n",
                      (UINT64)st, (UINT64)n);
        return FALSE;
    }
    if (f.magic != SF_MAGIC || f.version != SF_VERSION || f.size != sf_size) {
        serial_print("[FLASH] saved image header mismatch — keeping ROM\n");
        return FALSE;
    }
    /* The guard that matters: a saved array carries THIS ROM's ESCD/DMI.  On a
     * different ROM those offsets mean something else, and restoring them would
     * quietly corrupt the new firmware. */
    if (f.rom_fingerprint != sf_rom_fingerprint) {
        serial_printf("[FLASH] saved image belongs to another ROM "
                      "(fp %x != %x) — keeping ROM\n",
                      (UINT64)f.rom_fingerprint, (UINT64)sf_rom_fingerprint);
        return FALSE;
    }

    for (UINT32 i = 0; i < sf_size; i++)
        sf_array[i] = f.array[i];

    sf_dirty = FALSE;
    serial_print("[FLASH] restored from metadata partition\n");
    return TRUE;
}

void sysflash_flush_if_dirty(void)
{
    if (!sf_present || !sf_dirty || !meta_is_mounted())
        return;

    static sysflash_file_t f __attribute__((aligned(512)));

    f.magic           = SF_MAGIC;
    f.version         = SF_VERSION;
    f.reserved0       = 0;
    f.rom_fingerprint = sf_rom_fingerprint;
    f.size            = sf_size;
    for (UINT32 i = 0; i < sizeof(f.reserved); i++) f.reserved[i] = 0;
    for (UINT32 i = 0; i < sf_size; i++)            f.array[i]    = sf_array[i];

    if (EFI_ERROR(meta_write_file(SF_META_PATH, &f, sizeof(f)))) {
        serial_print("[FLASH] save failed\n");
        return;
    }
    sf_dirty = FALSE;
    sf_report_delta();
    serial_print("[FLASH] saved to metadata partition\n");
}

void sysflash_tick_1hz(void)
{
    /* A burst can end without another flash access ever arriving; the window
     * still has to shut so the last page reaches the array (and the save file).
     * One second is far past t_BLC — this is the backstop, not the mechanism. */
    sf_page_expire();

    /* A page load left hanging (host stopped mid-page) still commits: the real
     * part completes the write ~210 us after the last byte, so a page that never
     * reached 128 bytes must not sit in the buffer forever. */
    if (sf_cmd_state == 7 && sf_page_bytes)
        sf_page_commit();

    if (sf_flush_settle && --sf_flush_settle == 0)
        sysflash_flush_if_dirty();
}
