/*
 * emu8k.c — drives the 86Box EMU8000 model (emu8k_core.c) on its own thread.
 *
 * The synthesis is floating point and heavy, so nothing of it runs on the vCPU:
 *   guest thread : every register write goes on a queue stamped with G.  A read that needs the
 *                  chip goes on the same queue, wakes the thread and spins for the answer.  The
 *                  pointer register (base+0x802) and the sample counter need no chip and are
 *                  answered on the spot.
 *   module thread: owns the chip.  Keeps it AHEAD_US behind G, applies each entry at its instant,
 *                  leaves 48 kHz frames in a ring where a slot is one fixed instant of G.
 *   audio worker : reads the ring LAG_US behind G, through the CT1745's FM and master volume.
 * No locks.  A snapshot parks the thread.
 */

#include "guest/sound/emu8k.h"
#include "guest/sound/emu8k_core.h"
#include "guest/sound/audio.h"
#include "guest/sound/sb16.h"
#include "guest/ioport.h"
#include "guest/pci/piix4_acpi.h"
#include "fs/meta.h"
#include "tools/gtime.h"
#include "tools/serial.h"
#include "tools/snapshot.h"
#include "tools/tsc.h"

#include <linux/futex.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CHIP_RATE 44100u
static emu8k_t *g_chip;
static int16_t *g_rom;
static UINT16   g_base, g_ram_kb;
static BOOLEAN  g_on;

/* ------------------------------------------------------------------ */
/* Guest → module thread                                               */
/* ------------------------------------------------------------------ */

#define KIND_WRITE16 0
#define KIND_READ16  1
#define KIND_READ8   2
#define KIND_WRITE8  3

typedef struct {
    UINT64 t;
    UINT16 port, val;
    UINT8  ptr, kind;
} entry_t;

#define Q_SIZE 262144u       /* a sample upload is one entry a word */
static entry_t *q;
static volatile UINT32 q_head, q_tail;

static UINT8  g_ptr;         /* the pointer register, as the guest wrote it */
static UINT8  g_rand;

static volatile UINT32 g_read_done;   /* sequence: the answer for this entry is in g_read_val */
static volatile UINT16 g_read_val;
static UINT32 g_read_seq;
static volatile UINT32 g_wake;        /* futex word */
/* §awe-flush — the guest is spinning (a read, or a full queue): everything queued is due NOW.
 * Waiting for an entry's G would never end on a paced run, where G stands still while the vCPU
 * spins; on any other run it would hold the vCPU for AHEAD_US at every read after a write. */
static volatile UINT32 g_flush;

static inline void wake_thread(void)
{
    __atomic_store_n(&g_wake, 1, __ATOMIC_RELEASE);
    syscall(SYS_futex, &g_wake, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}

static void q_put(UINT16 port, UINT16 val, UINT8 kind)
{
    UINT32 tail = q_tail, next = (tail + 1) % Q_SIZE;
    if (next == __atomic_load_n(&q_head, __ATOMIC_ACQUIRE)) {   /* full: the thread is behind */
        __atomic_store_n(&g_flush, 1, __ATOMIC_RELEASE);
        wake_thread();
        while (next == __atomic_load_n(&q_head, __ATOMIC_ACQUIRE))
            __builtin_ia32_pause();
        __atomic_store_n(&g_flush, 0, __ATOMIC_RELEASE);
    }
    /* §awe-dword — the guest writes a 32-bit register as low word then high word.  A chip sample
     * between the two runs on «new low + old high»: that address is past the new loop end, the
     * oscillator wraps, emu8k_run writes the result back to CCCA, and the high word then freezes
     * a low word that is wrong.  The note starts up to a loop length before its sample, in another
     * instrument (Doom 2 MAP03: 149 of 2255 notes, a stray pitched sound at a different moment
     * each time).  Hence the pair gets one instant and no sample can fall between. */
    {
        static UINT64 last_t;
        static UINT16 last_port;
        static UINT8  last_ptr, last_ok;
        const BOOLEAN pair = kind == KIND_WRITE16 && last_ok && (port & 2) && last_port == port - 2
                             && last_ptr == g_ptr;
        q[tail].t = pair ? last_t : guest_now();
        last_t = q[tail].t;
        last_port = port;
        last_ptr = g_ptr;
        last_ok = kind == KIND_WRITE16;
    }
    q[tail].port = port;
    q[tail].val = val;
    q[tail].ptr = g_ptr;
    q[tail].kind = kind;
    __atomic_store_n(&q_tail, next, __ATOMIC_RELEASE);
}

/* The window the guest used → 86Box's addresses (it decodes addr & 0xF02 on a 0x620 card). */
static inline UINT16 canon(UINT16 port)
{
    return (UINT16)(0x600u + ((port - g_base) & 0xC00u) + (port & 3u));
}

static UINT16 read_chip(UINT16 port, UINT8 kind)
{
    const UINT32 seq = ++g_read_seq;
    q_put(port, seq & 0xFFFF, kind);
    __atomic_store_n(&g_flush, 1, __ATOMIC_RELEASE);
    wake_thread();
    while (__atomic_load_n(&g_read_done, __ATOMIC_ACQUIRE) != seq)
        __builtin_ia32_pause();
    __atomic_store_n(&g_flush, 0, __ATOMIC_RELEASE);
    return g_read_val;
}

/* 86Box emu8k_inw: LS 5 bits voice, next 3 register, MS byte the VLSI test register that moves. */
static UINT16 pointer_read(void)
{
    g_rand = (g_rand + 1) & 0x1F;
    return (UINT16)(((0x80u | g_rand) << 8) | g_ptr);
}

static inline UINT16 wc_now(void)
{
    const UINT64 num = tsc_per_us * 1000000ull;
    return (UINT16)(((unsigned __int128)guest_now() * CHIP_RATE) / num);
}

static UINT16 emu_read16(UINT16 p)
{
    const UINT16 port = canon(p);
    if ((port & 0xF02) == 0xE02)
        return pointer_read();
    if ((port & 0xF02) == 0xA02 && g_ptr == ((1u << 5) | 27u))      /* WC: the guest times by it */
        return wc_now();
    return read_chip(port, KIND_READ16);
}

static void emu_write16(UINT16 p, UINT16 val)
{
    const UINT16 port = canon(p);
    if ((port & 0xF02) == 0xE02) {
        g_ptr = (UINT8)val;
        return;
    }
    q_put(port, val, KIND_WRITE16);
}

static UINT8 emu_read8(UINT16 p)
{
    const UINT16 port = canon(p);
    if ((port & 0xF03) == 0xE02) return (UINT8)pointer_read();
    if ((port & 0xF03) == 0xE03) return (UINT8)(pointer_read() >> 1);    /* emu8k_inb, as it is */
    return (UINT8)read_chip(port, KIND_READ8);
}

static void emu_write8(UINT16 p, UINT8 val)
{
    const UINT16 port = canon(p);
    if ((port & 0xF03) == 0xE02) {
        g_ptr = val;
        return;
    }
    if ((port & 0xF03) == 0xE03)
        return;                          /* emu8k_outb would clear the voice and register bits' low */
    q_put(port, val, KIND_WRITE8);
}

/* ------------------------------------------------------------------ */
/* Module thread                                                       */
/* ------------------------------------------------------------------ */

#define RING_FRAMES 16384u
#define RING_MASK   (RING_FRAMES - 1u)
static INT32  g_ring[RING_FRAMES][2];
static volatile UINT64 g_head;
static UINT64 g_t0;
static UINT64 g_chip_n;               /* chip samples since g_t0 */

#define AHEAD_US 4000u
#define LAG_US   25000u
#define SLIP_US  60000u
#define IDLE_S   3u

static UINT32 g_phase;
static INT32  g_prev[2];
static UINT64 g_quiet;

static volatile UINT8 g_park_req, g_parked;

static inline UINT64 slot48(UINT64 t)
{
    const UINT64 num = tsc_per_us * 1000000ull;
    return t > g_t0 ? (UINT64)(((unsigned __int128)(t - g_t0) * AUDIO_RATE) / num) : 0;
}

static inline UINT64 n_of(UINT64 t)
{
    const UINT64 num = tsc_per_us * 1000000ull;
    return t > g_t0 ? (UINT64)(((unsigned __int128)(t - g_t0) * CHIP_RATE) / num) : 0;
}

/* One chip sample onto the 48 kHz grid, linear between chip samples. */
static inline void post(INT32 l, INT32 r)
{
    g_phase += AUDIO_RATE;
    while (g_phase >= CHIP_RATE) {
        const UINT32 over = g_phase - CHIP_RATE;
        const INT64 w = (INT64)over * 4096 / AUDIO_RATE;
        const UINT64 h = g_head;
        g_ring[h & RING_MASK][0] = (INT32)(((INT64)l * (4096 - w) + (INT64)g_prev[0] * w) >> 12);
        g_ring[h & RING_MASK][1] = (INT32)(((INT64)r * (4096 - w) + (INT64)g_prev[1] * w) >> 12);
        __atomic_store_n(&g_head, h + 1, __ATOMIC_RELEASE);
        g_phase = over;
    }
    g_prev[0] = l;
    g_prev[1] = r;
    if (l > 1 || l < -1 || r > 1 || r < -1)
        g_quiet = 0;
    else
        g_quiet++;
}

/* Quiet is not enough: a guest may time itself by the position of a voice it cannot hear, so the
 * chip only stops once no oscillator is moving. */
static BOOLEAN chip_can_sleep(void)
{
    if (g_quiet < (UINT64)IDLE_S * CHIP_RATE)
        return FALSE;
    for (int v = 0; v < 32; v++)
        if (g_chip->voice[v].cpf_curr_pitch)
            return FALSE;
    return TRUE;
}

static void run_chip(UINT32 n)
{
    while (n) {
        const UINT32 k = n > WTBUFLEN ? WTBUFLEN : n;
        emu8k_run(g_chip, (int)k);
        for (UINT32 i = 0; i < k; i++)
            post(g_chip->buffer[i * 2], g_chip->buffer[i * 2 + 1]);
        g_chip_n += k;
        n -= k;
    }
}

static void apply(const entry_t *e)
{
    g_chip->cur_voice = e->ptr & 31;
    g_chip->cur_reg = (e->ptr >> 5) & 7;
    switch (e->kind) {
    case KIND_WRITE16: emu8k_outw(e->port, e->val, g_chip); break;
    case KIND_WRITE8:  emu8k_outb(e->port, (uint8_t)e->val, g_chip); break;
    case KIND_READ16:
    case KIND_READ8: {
        /* the guest is spinning on this: only the sequence's low half travels */
        const UINT32 seq = (g_read_done & 0xFFFF0000u) | e->val;
        g_read_val = e->kind == KIND_READ16 ? emu8k_inw(e->port, g_chip) : emu8k_inb(e->port, g_chip);
        __atomic_store_n(&g_read_done, e->val < (g_read_done & 0xFFFF) ? seq + 0x10000u : seq, __ATOMIC_RELEASE);
        break;
    }
    default: break;
    }
}

/* Pending writes reach the chip before a save, so the queue never travels.  Thread side. */
static void drain(void)
{
    UINT32 head = q_head;
    const UINT32 tail = __atomic_load_n(&q_tail, __ATOMIC_ACQUIRE);
    while (head != tail) {
        const entry_t e = q[head];
        g_chip->cur_voice = e.ptr & 31;
        g_chip->cur_reg = (e.ptr >> 5) & 7;
        if (e.kind == KIND_WRITE16)
            emu8k_outw(e.port, e.val, g_chip);
        else if (e.kind == KIND_WRITE8)
            emu8k_outb(e.port, (uint8_t)e.val, g_chip);
        head = (head + 1) % Q_SIZE;
    }
    __atomic_store_n(&q_head, head, __ATOMIC_RELEASE);
}

static volatile UINT8 g_park_drain;

static void *emu_thread(void *arg)
{
    (void)arg;
    for (;;) {
        if (__atomic_load_n(&g_park_req, __ATOMIC_ACQUIRE)) {
            if (g_park_drain)
                drain();
            __atomic_store_n(&g_parked, 1, __ATOMIC_RELEASE);
            while (__atomic_load_n(&g_park_req, __ATOMIC_ACQUIRE))
                usleep(100);
            __atomic_store_n(&g_parked, 0, __ATOMIC_RELEASE);
        }
        {
            const UINT64 now = guest_now(), ahead = (UINT64)AHEAD_US * tsc_per_us;
            const UINT64 tgt_n = n_of(now > ahead ? now - ahead : 0);
            const UINT64 slip_n = (UINT64)SLIP_US * CHIP_RATE / 1000000u;
            UINT32 head = q_head;
            const BOOLEAN flush = __atomic_load_n(&g_flush, __ATOMIC_ACQUIRE) != 0;
            const UINT32 tail = __atomic_load_n(&q_tail, __ATOMIC_ACQUIRE);

            /* Silent with nothing to do, far behind, or a load moved G backwards: land on «now». */
            if ((head == tail && chip_can_sleep())
                || g_chip_n + slip_n * 4u < tgt_n || g_chip_n > tgt_n + slip_n) {
                g_chip_n = tgt_n;
                __atomic_store_n(&g_head, slot48(now > ahead ? now - ahead : 0), __ATOMIC_RELEASE);
            }

            while (head != tail) {
                const entry_t e = q[head];
                const BOOLEAN rd = e.kind == KIND_READ16 || e.kind == KIND_READ8;
                UINT64 n = n_of(e.t);
                /* A stamp ahead of «now» is from before a load moved G. */
                if (e.t > now + (UINT64)SLIP_US * tsc_per_us)
                    n = g_chip_n;
                if (!rd && !flush && n > tgt_n)
                    break;                /* not due yet */
                if (n > g_chip_n) {
                    UINT64 d = n - g_chip_n;
                    run_chip(d > slip_n * 4u ? (UINT32)(slip_n * 4u) : (UINT32)d);
                    if (d > slip_n * 4u)
                        g_chip_n = n;
                }
                apply(&e);
                g_quiet = rd ? g_quiet : 0;
                head = (head + 1) % Q_SIZE;
                __atomic_store_n(&q_head, head, __ATOMIC_RELEASE);
            }
            if (g_chip_n < tgt_n && !chip_can_sleep()) {
                const UINT64 d = tgt_n - g_chip_n;
                run_chip(d > WTBUFLEN * 4u ? WTBUFLEN * 4u : (UINT32)d);
                if (g_chip_n < tgt_n)
                    continue;
            }
        }
        {   /* until the next millisecond, or a read */
            struct timespec ts = { 0, chip_can_sleep() ? 1000000 : 500000 };
            __atomic_store_n(&g_wake, 0, __ATOMIC_RELEASE);
            if (!__atomic_load_n(&g_flush, __ATOMIC_ACQUIRE))
                syscall(SYS_futex, &g_wake, FUTEX_WAIT_PRIVATE, 0, &ts, NULL, 0);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Audio worker                                                        */
/* ------------------------------------------------------------------ */

/* §vol-staging: Staging has no AWE.  86Box does not divide the wavetable by 3 where it divides
 * voice and FM (sb_get_wavetable_buffer_sb16_awe32), and SB voice is now +3.07 dB over 86Box;
 * the same +3.07 dB here keeps the two as 86Box balances them.  Q16. */
#define AWE_STAGE_Q16 93360u

static void emu_render(void *ctx, INT16 *buf, UINT32 frames)
{
    static UINT64 rd;
    static INT32 hold[2];
    UINT32 gain[2];
    (void)ctx;

    sb16_fm_master_gain_q16(gain);
    gain[0] = (UINT32)(((UINT64)gain[0] * AWE_STAGE_Q16) >> 16);
    gain[1] = (UINT32)(((UINT64)gain[1] * AWE_STAGE_Q16) >> 16);
    {
        const UINT64 now = guest_now(), lag = gtime_lag_tsc(LAG_US);
        const UINT64 target = slot48(now > lag ? now - lag : 0);
        const UINT64 slip = (UINT64)SLIP_US * AUDIO_RATE / 1000000u;
        const UINT64 head = __atomic_load_n(&g_head, __ATOMIC_ACQUIRE);

        if (rd + slip < target || rd > target + slip)
            rd = target;
        for (UINT32 i = 0; i < frames; i++) {
            INT64 l, r;
            if (rd < head) {
                if (head - rd > RING_FRAMES)
                    rd = head - RING_FRAMES;
                hold[0] = g_ring[rd & RING_MASK][0];
                hold[1] = g_ring[rd & RING_MASK][1];
                rd++;
            } else {                     /* asleep: ease off the last value */
                hold[0] -= hold[0] / 64;
                hold[1] -= hold[1] / 64;
            }
            l = ((INT64)hold[0] * gain[0]) >> 16;
            r = ((INT64)hold[1] * gain[1]) >> 16;
            buf[i * 2u]     = (INT16)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
            buf[i * 2u + 1] = (INT16)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Snapshot                                                            */
/* ------------------------------------------------------------------ */

static void park(BOOLEAN do_drain)
{
    /* The guest is stopped: no reader is spinning. */
    g_park_drain = do_drain;
    __atomic_store_n(&g_park_req, 1, __ATOMIC_RELEASE);
    wake_thread();
    while (!__atomic_load_n(&g_parked, __ATOMIC_ACQUIRE))
        __builtin_ia32_pause();
}

static void unpark(void)
{
    __atomic_store_n(&g_park_req, 0, __ATOMIC_RELEASE);
}

static UINT32 ram_bytes(void) { return (UINT32)g_ram_kb * 1024u; }

static UINT32 snap_size(void)
{
    return (UINT32)sizeof(emu8k_t) + 16u + ram_bytes();
}

static EFI_STATUS snap_save(struct meta_file *f)
{
    UINT32 hdr[4] = { 0x384B4D45u, (UINT32)sizeof(emu8k_t), ram_bytes(), g_ptr };
    EFI_STATUS st;

    park(TRUE);
    st = meta_write(f, hdr, sizeof hdr);
    if (!EFI_ERROR(st)) st = meta_write(f, g_chip, sizeof(emu8k_t));
    if (!EFI_ERROR(st) && ram_bytes()) st = meta_write(f, g_chip->ram, ram_bytes());
    unpark();
    return st;
}

static EFI_STATUS snap_load(struct meta_file *f, UINT32 size)
{
    static emu8k_t tmp;
    UINT32 hdr[4];
    UINTN got = 0;
    EFI_STATUS st;

    if (size != snap_size())
        return EFI_COMPROMISED_DATA;
    st = meta_read(f, hdr, sizeof hdr, &got);
    if (EFI_ERROR(st)) return st;
    if (got != sizeof hdr || hdr[0] != 0x384B4D45u || hdr[1] != sizeof(emu8k_t) || hdr[2] != ram_bytes())
        return EFI_COMPROMISED_DATA;
    got = 0;
    st = meta_read(f, &tmp, sizeof tmp, &got);
    if (EFI_ERROR(st)) return st;
    if (got != sizeof tmp) return EFI_END_OF_FILE;

    park(FALSE);
    /* The queue belongs to the world being left. */
    __atomic_store_n(&q_head, __atomic_load_n(&q_tail, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    if (ram_bytes()) {
        got = 0;
        st = meta_read(f, g_chip->ram, ram_bytes(), &got);
        if (!EFI_ERROR(st) && got != ram_bytes()) st = EFI_END_OF_FILE;
    }
    if (!EFI_ERROR(st)) {
        /* The host pointers are this process's. */
        tmp.ram = g_chip->ram;
        tmp.rom = g_chip->rom;
        tmp.empty = g_chip->empty;
        memcpy(tmp.ram_pointers, g_chip->ram_pointers, sizeof tmp.ram_pointers);
        *g_chip = tmp;
        g_ptr = (UINT8)hdr[3];
        g_quiet = 0;
    }
    unpark();
    return st;
}

static snapshot_device_ops_t k_snap = {
    .name        = "emu8k",
    .magic       = 0x384B4D45U,    /* 'EMK8' */
    .version     = 1,
    .size        = snap_size,
    .fingerprint = NULL,
    .save_stream = snap_save,
    .load_stream = snap_load,
};

/* ------------------------------------------------------------------ */
/* Init                                                                */
/* ------------------------------------------------------------------ */

static char g_rom_pick[512];       /* Devices ▶ Audio ▶ ROM File (machine.c) */
void emu8k_set_rom_file(const char *path)
{
    g_rom_pick[0] = 0;
    if (path) snprintf(g_rom_pick, sizeof g_rom_pick, "%s", path);
}

static BOOLEAN load_rom(void)
{
    char buf[512];
    const char *env = getenv("AWE_ROM_FILE"), *meta = meta_asset_root();
    if (g_rom_pick[0]) env = g_rom_pick;       /* the user's pick before the env/folder search */
    const char *paths[3] = { env, NULL, "tools/86box/roms/sound/creative/awe32.raw" };
    if (meta && *meta) {
        snprintf(buf, sizeof buf, "%s/MIDI/ROMS/awe32.raw", meta);
        paths[1] = buf;
    }
    for (int i = 0; i < 3; i++) {
        FILE *fp = paths[i] && *paths[i] ? fopen(paths[i], "rb") : NULL;
        if (fp) {
            size_t n = fread(g_rom, 1, 1048576, fp);
            fclose(fp);
            if (n == 1048576) {
                serial_printf("[AWE] sample ROM: %a\n", paths[i]);
                return TRUE;
            }
        }
    }
    return FALSE;
}

void emu8k_init(UINT16 base, UINT16 ram_kb)
{
    static pthread_t th;

    if (g_on)
        return;
    g_base = base;
    g_ram_kb = ram_kb;
    g_chip = calloc(1, sizeof *g_chip);
    g_rom = calloc(1, 1048576);
    q = calloc(Q_SIZE, sizeof *q);
    if (!g_chip || !g_rom || !q) {
        serial_print("[AWE] no memory for the chip\n");
        return;
    }
    if (!load_rom())
        serial_print("[AWE] no awe32.raw ($AWE_ROM_FILE · META /MIDI/ROMS): the ROM bank is silent\n");
    emu8k_core_init(g_chip, g_rom, ram_kb);

    piix4_acpi_leave_ports(base, 4);
    for (UINT32 w = 0; w < 3; w++)
        for (UINT32 i = 0; i < 4; i++) {
            const UINT16 p = (UINT16)(base + w * 0x400u + i);
            ioport_set_read8(p, emu_read8);
            ioport_set_write8(p, emu_write8);
            if (!(i & 1)) {
                ioport_set_read16(p, emu_read16);
                ioport_set_write16(p, emu_write16);
            }
        }
    g_t0 = guest_now();
    g_on = TRUE;
    audio_register_source(emu_render, NULL, AUDIO_GAIN_UNITY);
    snapshot_register(&k_snap);
    if (pthread_create(&th, NULL, emu_thread, NULL) == 0)
        pthread_detach(th);
    else
        serial_print("[AWE] no thread for the chip\n");
    serial_printf("[AWE] EMU8000 at %x, %d KB RAM\n", (UINT64)base, (INT64)ram_kb);
}
