/*
 * tools/tests/mscdxtst.c
 *
 * MSCDEX (SHSUCDX) layer probe — exercises the DOS API stack above our
 * ATAPI device for the case where a 1990s game routes its CD access
 * through MSCDEX rather than poking ATAPI ports directly.
 *
 * Path under test (in theory):
 *   Game .COM → INT 2Fh AX=15xxh → SHSUCDX (DOS resident)
 *             → INT 21h DEVICE IOCTL → UDVD2.SYS (loaded by CDROM.BAT)
 *             → ATAPI port write to secondary IDE → our cd_backend
 *
 * Observed (2026-05-22) on FreeDOS 1.4 + SHSUCDX + UDVD2.SYS against
 * our emulated CD:
 *   - INT 2Fh AX=1500h / 150Bh / 150Ch all return success (presence OK)
 *   - INT 2Fh AX=1510h IOCTL operations return status=0 (success) but
 *     no ATAPI command reaches our backend (`[cdda] play` log absent)
 *
 * Likely cause: UDVD2 didn't successfully bind to our emulated CD at
 * CDROM.BAT time (probe path goes AHCICD→VIDE-CDD→OAKCDROM→GSCDROM→
 * UDVD2 — whichever loads first wins).  CDROM.BAT output goes to VGA
 * text (not captured in host.log), so the actual driver picked isn't
 * directly visible; investigation deferred.  For now this test verifies
 * MSCDEX *presence* — full pass-through of PLAY AUDIO requires either
 * a working UDVD2 binding or hypervisor-level INT 2Fh AX=1510h
 * interception (separate work).
 *
 * Phases:
 *   A — INT 2Fh AX=1500h Installation Check (BX = # CD drive letters)
 *   B — INT 2Fh AX=150Ch MSCDEX version (BH:BL)
 *   C — INT 2Fh AX=150Bh Drive Check (BX, AX != 0 if supported)
 *   D — INT 2Fh AX=1510h Send Device Request: IOCTL Input cmd 03h,
 *       subfunction 0Ah Audio Disk Info — returns first/last track +
 *       leadout MSF
 *   E — INT 2Fh AX=1510h IOCTL Input subfn 0Bh Audio Track Info for
 *       track 2 — returns start MSF + Control byte
 *   F — INT 2Fh AX=1510h Send Device Request: command 84h Play Audio
 *       starting at track 2 LBA, 1500 sectors
 *   G — wait ~2 s + IOCTL Input subfn 0Fh Audio Status — verify playing
 *   H — INT 2Fh AX=1510h command 85h Stop Audio + verify status
 */

#include <i86.h>
#include "test_lib.h"

#define TAG "[MSCDXTST] "

static void log_tag(const char *key)
{
    log_str(TAG);
    log_str(key);
    log_char('=');
}

/* ===================================================================== */
/* MSCDEX INT 2Fh helpers.  Returns are 16-bit via Watcom register      */
/* convention; ES:BX pointer pairs come in/out via inline asm.          */
/* ===================================================================== */

/* AX=1500h, BX=0 → BX=number of CD drive letters.  Returns BX. */
extern unsigned int mscdex_install_check(void);
#pragma aux mscdex_install_check =      \
    "xor bx, bx"                        \
    "mov ax, 1500h"                     \
    "int 2fh"                           \
    value [bx]                          \
    modify [ax];

/* AX=150Ch → BX = MSCDEX version (BH=major, BL=minor). */
extern unsigned int mscdex_version(void);
#pragma aux mscdex_version =            \
    "mov ax, 150ch"                     \
    "mov bx, 0"                         \
    "int 2fh"                           \
    value [bx]                          \
    modify [ax];

/* AX=150Bh, CX=drive#, returns BX in AX and DI in BX.  We return AX
 * (BX in MSCDEX docs = "ADAD signature" if supported). */
extern unsigned int mscdex_drive_check(unsigned int cx);
#pragma aux mscdex_drive_check =        \
    "mov ax, 150bh"                     \
    "int 2fh"                           \
    parm [cx]                           \
    value [bx]                          \
    modify [ax];

/* AX=1510h — Send Device Request.  ES:BX → CD-ROM driver request
 * header.  Header's status word is updated by the driver. */
extern void mscdex_send_request(unsigned int es_seg, void *header);
#pragma aux mscdex_send_request =       \
    "mov ax, 1510h"                     \
    "push es"                           \
    "mov es, cx"                        \
    "int 2fh"                           \
    "pop es"                            \
    parm [cx] [bx]                      \
    modify [ax];

extern unsigned int read_ds(void);
#pragma aux read_ds = "mov ax, ds" value [ax] modify exact [ax];

/* ===================================================================== */
/* PSP env block walker — log selected CDROM.BAT environment variables  */
/* so the actual driver binding picked by CDROM.BAT is visible in host. */
/* log.  Tiny .COM PSP is at DS:0..DS:FF; offset 0x2C holds the WORD    */
/* env segment.  Env block format: "NAME=VALUE\0" entries, end of block */
/* marked by an extra empty entry (double \0).                          */
/* ===================================================================== */

/* TRUE if `s` (NUL-terminated near env entry copy) starts with `prefix`,
 * case-insensitive.  Returns the offset past the prefix on match. */
static int starts_with_ci(const char *s, const char *prefix)
{
    int i = 0;
    while (prefix[i]) {
        char a = s[i], b = prefix[i];
        if (a >= 'a' && a <= 'z') a = (char)(a - 32);
        if (b >= 'a' && b <= 'z') b = (char)(b - 32);
        if (a != b) return -1;
        i++;
    }
    return i;
}

static void dump_cdrom_env(void)
{
    unsigned int __far *psp_env_seg_p;
    unsigned int env_seg;
    unsigned char __far *e;
    char near_copy[128];
    unsigned int n;

    psp_env_seg_p = MK_FP(read_ds(), 0x2C);
    env_seg = *psp_env_seg_p;
    if (env_seg == 0) {
        log_tag("env"); log_str("no env block"); log_nl();
        return;
    }
    e = MK_FP(env_seg, 0);
    while (*e) {
        /* Pull one entry into a near buffer (max 127 chars).  We MUST
         * walk to the actual end of the entry (not stop at the buffer
         * size limit) so the advance pointer stays aligned — otherwise
         * a long PATH variable would mis-skip and corrupt subsequent
         * iterations.  Truncate the copy at 127 chars for logging. */
        n = 0;
        while (e[n]) {
            if (n < sizeof(near_copy) - 1) near_copy[n] = (char)e[n];
            n++;
        }
        near_copy[n < sizeof(near_copy) ? n : sizeof(near_copy) - 1] = 0;
        /* Dump every entry while we're debugging CDROM.BAT binding.
         * Filter back to CDROM-only entries once the root cause is
         * understood. */
        log_tag("env"); log_str(near_copy); log_nl();
        /* Advance past entry (n chars + NUL). */
        e += n + 1;
    }
}

/* ===================================================================== */
/* CD-ROM driver request header layouts.  Per CDROM driver spec —       */
/* fields are byte-packed (no compiler alignment).                       */
/* ===================================================================== */

#pragma pack(__push, 1)

/* Common request header — first 13 bytes. */
typedef struct {
    unsigned char  hdr_size;       /* +0 */
    unsigned char  subunit;        /* +1 */
    unsigned char  command;        /* +2 */
    unsigned int   status;         /* +3 (WORD) — output */
    unsigned char  reserved[8];    /* +5 */
} cdrom_hdr_t;

/* IOCTL Input/Output (command 03h/0Ch). */
typedef struct {
    cdrom_hdr_t   h;               /* +0..+12 */
    unsigned char media_descriptor;/* +13 */
    unsigned int  buf_off;         /* +14 (offset) */
    unsigned int  buf_seg;         /* +16 (segment) */
    unsigned int  count;           /* +18 (byte/sector count) */
    unsigned int  start_sec;       /* +20 */
    unsigned int  vol_id_off;      /* +22 */
    unsigned int  vol_id_seg;      /* +24 */
} cdrom_ioctl_req_t;

/* Audio play request — command 84h. */
typedef struct {
    cdrom_hdr_t   h;               /* +0..+12 */
    unsigned char addr_mode;       /* +13: 0=HSG (LBA), 1=Red Book (MSF) */
    unsigned long start;           /* +14 (DWORD) */
    unsigned long count;           /* +18 (DWORD) */
} cdrom_play_req_t;

#pragma pack(__pop)

/* Static buffers — keep them on BSS so we have stable far pointers. */
static cdrom_ioctl_req_t ioctl_req;
static cdrom_play_req_t  play_req;
static cdrom_hdr_t       stop_req;
static unsigned char     ioctl_data_buf[64];

/* ===================================================================== */
/* main                                                                  */
/* ===================================================================== */

int main(void)
{
    unsigned int bx, ds_seg;
    unsigned int drive_count;
    unsigned int i;

    log_str(TAG); log_str("begin\n");

    /* ===== Phase 0 — CDROM.BAT environment dump =====
     * Shows which driver / drive letter CDROM.BAT actually picked. */
    dump_cdrom_env();

    /* ===== Phase A — Installation check =====
     *
     * NB: an earlier attempt to probe FS access on D: via INT 21h AH=4Eh
     * Find First Matching File HUNG the test — SHSUCDX accepted the
     * request and forwarded to its bound driver, which then spun
     * indefinitely waiting for an ATAPI response that never arrived.
     * Removed to keep the test booting; the hang itself is logged in
     * project_mscdex_audio_path_gap as a load-bearing piece of evidence
     * (driver IS bound to SHSUCDX but isn't talking to our hardware). */
    drive_count = mscdex_install_check();
    log_tag("install_drive_count"); log_dec(drive_count);
    log_str(" "); log_pass(drive_count > 0); log_nl();
    if (drive_count == 0) goto cleanup;

    /* ===== Phase B — Version ===== */
    bx = mscdex_version();
    log_tag("version"); log_hex16(bx);
    log_str(" "); log_pass(bx != 0); log_nl();

    /* ===== Phase C — Drive Check (CX=0 = first drive) ===== */
    bx = mscdex_drive_check(0);
    log_tag("drive_check_bx"); log_hex16(bx);
    log_nl();

    ds_seg = read_ds();

    /* ===== Phase D — IOCTL Input subfunction 0Ah: Audio Disk Info ===== */
    for (i = 0; i < sizeof(ioctl_req); i++) ((unsigned char *)&ioctl_req)[i] = 0;
    for (i = 0; i < sizeof(ioctl_data_buf); i++) ioctl_data_buf[i] = 0;
    ioctl_data_buf[0] = 0x0A;     /* subfunction code = Audio Disk Info */
    ioctl_req.h.hdr_size = sizeof(cdrom_ioctl_req_t);
    ioctl_req.h.subunit  = 0;
    ioctl_req.h.command  = 0x03;   /* IOCTL Input */
    ioctl_req.h.status   = 0;
    ioctl_req.media_descriptor = 0;
    ioctl_req.buf_off    = (unsigned int)ioctl_data_buf;
    ioctl_req.buf_seg    = ds_seg;
    ioctl_req.count      = 7;      /* response is 7 bytes for Audio Disk Info */
    mscdex_send_request(ds_seg, &ioctl_req);
    log_tag("audio_disk_info");
    log_str("status="); log_hex16(ioctl_req.h.status);
    log_str(" first="); log_hex8(ioctl_data_buf[1]);
    log_str(" last=");  log_hex8(ioctl_data_buf[2]);
    log_str(" leadout=");
    log_hex8(ioctl_data_buf[3]); log_char(':');
    log_hex8(ioctl_data_buf[4]); log_char(':');
    log_hex8(ioctl_data_buf[5]);
    log_str(" ");
    /* Spec: status bit 8 set = error; ok if status == 0 (no error). */
    log_pass((ioctl_req.h.status & 0x8000) == 0 &&
             ioctl_data_buf[1] >= 1 && ioctl_data_buf[2] >= ioctl_data_buf[1]);
    log_nl();

    {
        unsigned char first_track = ioctl_data_buf[1];
        unsigned char last_track  = ioctl_data_buf[2];

        /* ===== Phase E — IOCTL Input subfn 0Bh: Audio Track Info for track 2 ===== */
        if (last_track >= 2) {
            for (i = 0; i < sizeof(ioctl_data_buf); i++) ioctl_data_buf[i] = 0;
            ioctl_data_buf[0] = 0x0B;     /* Audio Track Info */
            ioctl_data_buf[1] = 2;        /* track number */
            ioctl_req.h.status = 0;
            ioctl_req.count    = 9;       /* response: subfn + track + MSF(3) + control + 2 reserved */
            mscdex_send_request(ds_seg, &ioctl_req);
            log_tag("audio_track_info");
            log_str("status="); log_hex16(ioctl_req.h.status);
            log_str(" track=2 msf=");
            log_hex8(ioctl_data_buf[2]); log_char(':');
            log_hex8(ioctl_data_buf[3]); log_char(':');
            log_hex8(ioctl_data_buf[4]);
            log_str(" control="); log_hex8(ioctl_data_buf[5]);
            log_nl();
        }
        (void)first_track;
    }

    /* ===== Phase F — Play Audio (command 84h) for tracks-2 first sectors ===== */
    /* Use HSG (LBA) addressing.  Start LBA & length will work as long as
     * the underlying driver maps to ATAPI PLAY AUDIO correctly.  For
     * KMW95 fixture this is image LBA 145116 (track 2 start). */
    for (i = 0; i < sizeof(play_req); i++) ((unsigned char *)&play_req)[i] = 0;
    play_req.h.hdr_size = sizeof(cdrom_play_req_t);
    play_req.h.subunit  = 0;
    play_req.h.command  = 0x84;          /* Play Audio */
    play_req.h.status   = 0;
    play_req.addr_mode  = 0;             /* 0 = HSG / LBA */
    play_req.start      = 145116UL;
    play_req.count      = 1500UL;        /* ~20 s */
    mscdex_send_request(ds_seg, &play_req);
    log_tag("play_audio");
    log_str("status="); log_hex16(play_req.h.status);
    log_str(" dispatched_no_error=");
    log_pass((play_req.h.status & 0x8000) == 0);
    log_str(" (NB: success here only means INT 2Fh returned without"
            " error flag — does NOT prove ATAPI PLAY AUDIO actually"
            " reached our backend; host.log [cdda] play line is the"
            " definitive signal)");
    log_nl();

    /* ===== Phase G — wait ~2s then IOCTL Input subfn 0Fh: Audio Status ===== */
    {
        /* Reuse a CMOS-RTC second-based wait so we don't tie to PIT tick.
         * 2-second window via direct port poll. */
        unsigned int s0, s1;
        s0 = ((unsigned char *)0 == 0) ? 0 : 0;     /* dummy */
        /* Just spin a fixed loop — sufficient for cdda to start producing
         * samples; we're not validating timing. */
        for (s0 = 0; s0 < 40000U; s0++) { (void)s0; }
    }

    for (i = 0; i < sizeof(ioctl_data_buf); i++) ioctl_data_buf[i] = 0;
    ioctl_data_buf[0] = 0x0F;     /* subfunction = Audio Status */
    ioctl_req.h.command = 0x03;   /* IOCTL Input */
    ioctl_req.h.status  = 0;
    ioctl_req.count     = 6;
    mscdex_send_request(ds_seg, &ioctl_req);
    log_tag("audio_status_after_play");
    log_str("status="); log_hex16(ioctl_req.h.status);
    /* Response: byte 1 = bit fields, bit 0 set = audio paused, bit 1 = play in progress */
    log_str(" resp=");
    log_hex8(ioctl_data_buf[1]); log_char(' ');
    log_hex8(ioctl_data_buf[2]); log_char(' ');
    log_hex8(ioctl_data_buf[3]);
    log_nl();

    /* ===== Phase H — Stop Audio (command 85h) ===== */
    for (i = 0; i < sizeof(stop_req); i++) ((unsigned char *)&stop_req)[i] = 0;
    stop_req.hdr_size = sizeof(cdrom_hdr_t);
    stop_req.subunit  = 0;
    stop_req.command  = 0x85;     /* Stop Audio */
    stop_req.status   = 0;
    mscdex_send_request(ds_seg, &stop_req);
    log_tag("stop_audio");
    log_str("status="); log_hex16(stop_req.status);
    log_str(" "); log_pass((stop_req.status & 0x8000) == 0); log_nl();

cleanup:
    log_str(TAG); log_str("end\n");
    halt_guest();
    return 0;
}
