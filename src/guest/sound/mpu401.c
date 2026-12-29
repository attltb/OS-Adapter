/*
 * mpu401.c — Roland MPU-401 (UART mode) guest device emulation.
 *
 * See mpu401.h for what this chip is, what it deliberately is not, and
 * where the MIDI bytes go.
 *
 * Reference: tools/86box/src/src/sound/snd_mpu401.c (primary),
 *            docs/ref/bochs-master/iodev/sound/sb16.cc (independent lineage).
 */

#include "tools/debug/debug_printf.h"   /* DBG_CLS_MPU / DBG_CLS_MPURATE */
#include "guest/sound/mpu401.h"
#include "guest/sound/sb16.h"
#include "guest/ioport.h"
#include "tools/timer.h"
#include "tools/serial.h"
#include "tools/tsc.h"
#include "guest/sound/midi_state.h"
#include "tools/snapshot.h"

/* ================================================================== */
/* Constants                                                           */
/* ================================================================== */

/* Receive queue depth.  86Box MPU401_QUEUE.  In UART mode with no MIDI
 * input device the deepest this ever gets is 1 (a reset ACK), but the
 * depth is part of the programming model, not an implementation detail:
 * it is what an intelligent-mode host would see, and the snapshot
 * payload carries it. */
#define MPU401_QUEUE_LEN 32

#define MSG_MPU_ACK 0xFE

/*
 * How long the chip stays busy after a reset command.
 *
 * 86Box: MPU401_RESETBUSY (27.0f) * 33 µs = 891 µs (snd_mpu401.c:702).
 * ★The STRUCTURE is what we copy — "a reset command latches a busy window
 * during which further commands are deferred" — not the number as gospel:
 * a delay value from another emulator assumes that emulator's time axis
 * (feedback_reference_timings_assume_the_reference_clock).  Here the two
 * axes happen to share the axis that matters (both count host µs against
 * the guest's own progress), and the window only has to be long enough
 * that a driver polling the status register sees it, so the same 891 µs
 * is used unchanged and is measurable from the guest (tools/tests/device/
 * mpu401t.c reset-busy check).
 */
#define MPU401_RESET_BUSY_US 891

/* ================================================================== */
/* Device state                                                        */
/* ================================================================== */

static struct {
    /* Is there a chip on the card at all?  ★NOT the same as addr == 0.
     * A present block whose window is closed can be reopened by writing
     * mixer 0x84; an ABSENT one cannot, because there is nothing to
     * address — 86Box guards every 0x84 branch with `sb->mpu != NULL`
     * (snd_sb.c:1301).  Collapsing the two states would let the negative
     * control (mpu401_enabled = off) resurrect the device from inside the
     * guest, and the test that proves the port is gone would be measuring
     * a machine that still has one. */
    BOOLEAN present;

    UINT16  addr;            /* decoded base; 0 = decoded nowhere */

    /* The mode bit.  A UART-only card still HAS this: it powers on (and
     * lands after every reset) in the nominally-intelligent state where
     * command 0x3F is accepted, and 0x3F moves it to UART where only
     * 0xFF is.  Naming it uart_mode rather than carrying 86Box's MpuMode
     * enum keeps the one bit that is real and drops the one that is
     * not. */
    BOOLEAN uart_mode;

    /* Receive queue (chip → guest), 86Box's ring verbatim. */
    UINT8   queue[MPU401_QUEUE_LEN];
    UINT8   queue_pos;
    UINT8   queue_used;

    /* Whether the chip is currently asserting its interrupt.  The line
     * itself belongs to the SB16 (mixer 0x82 bit 2 + the card's IRQ), so
     * this is the chip's own view of what it has asked for. */
    BOOLEAN irq_pending;

    /* Reset busy window.  cmd_pending holds val+1 (0 = nothing deferred),
     * which is 86Box's encoding — it needs the zero to mean "empty" and
     * 0x00 is a legal command byte. */
    BOOLEAN reset_busy;
    UINT16  cmd_pending;
    int     reset_timer;     /* wheel handle, -1 = not armed */

    /* MIDI bytes accepted and dropped.  Diagnostic only — but it is the
     * only evidence that the data path ran at all, given the sink. */
    UINT32  midi_out_bytes;
} mpu;

static int mpu401_trace(void)   /* DBG_CLASSES=MPU */
{
    return debug_class_is_on(DBG_CLS_MPU);
}

/* ================================================================== */
/* The MIDI wire — where a byte written to the data port goes          */
/* ================================================================== */

/*
 * ★NOTHING PLUGGED IN IS A FIRST-CLASS STATE, not a stub.  On a real PC
 * the MPU-401 is a *port*: the sound comes from a module at the other end
 * of a DIN cable (an MT-32, an SC-55), and a port with nothing attached
 * swallows the stream in silence.  86Box does exactly this when its
 * `midi_device` is "none", and it is the configuration the oracle runs.
 * So the unattached path below is the faithful one, not a placeholder —
 * the same shape the COM/LPT layer settled on (DESIGN-SERIAL-LPT §1.2).
 *
 * What plugs in here is layer ③: a synthesiser device.  It is attached by
 * pointer-to-ops rather than a growing argument list, for the reason that
 * design note gives — 86Box paid for the alternative twice
 * (`serial_attach_ex_2`, `lpt_attach_ex` with nine arguments).
 */
static const midi_dev_ops_t *midi_dev;
static void                 *midi_dev_priv;

BOOLEAN midi_attach(const midi_dev_ops_t *ops, void *priv)
{
    if (midi_dev)
        return FALSE;              /* one module on the wire, as on the DIN */
    midi_dev = ops;
    midi_dev_priv = priv;
    serial_print("[MPU401] MIDI device attached\n");
    return TRUE;
}

BOOLEAN midi_is_attached(void)
{
    return midi_dev != NULL;
}

/* §midi-state — 복원 바이트가 나가는 통로.  그림자를 다시 먹이고(같은 값이므로
 * 무해하고, 파서 상태도 함께 정돈된다) sink 로 보낸다. */
static void mpu401_midi_out(UINT8 b);
void midi_state_wire_emit(UINT8 b) { mpu401_midi_out(b); }

static void mpu401_midi_out(UINT8 b)
{
    mpu.midi_out_bytes++;
    if (mpu401_trace())
        serial_printf("[MPU401] midi out %02x\n", (INT64)b);
    /* §midi-state — 와이어에 나가는 모든 바이트가 여기를 지난다.  채널 상태
     * 그림자를 여기서 유지해야 스냅샷이 «게스트가 와이어에 써 넣은 것» 을 실을
     * 수 있다 (midi_state.h).  sink 가 무엇이든 상관없이. */
    midi_state_feed(b);
    if (midi_dev && midi_dev->write)
        midi_dev->write(midi_dev_priv, b);
}

/* Chip reset reaches the wire too: the module downstream has no other way
 * to learn that the host abandoned whatever it was in the middle of (a
 * half-sent SysEx, notes left ringing).  86Box's MPU401_Reset calls
 * midi_reset() for the same reason. */
static void mpu401_midi_wire_reset(void)
{
    midi_state_reset();          /* §midi-state — 와이어가 리셋되면 그림자도 */
    if (midi_dev && midi_dev->reset)
        midi_dev->reset(midi_dev_priv);
}

/* ================================================================== */
/* IRQ                                                                 */
/* ================================================================== */

/*
 * 86Box MPU401_UpdateIRQ.  A standalone MPU-401 drives its own PIC line;
 * the SB16's block has irq = 0 (snd_sb.c:3416 passes 0) and reaches the
 * bus only through the card, so for us there is exactly one path: the
 * SB16's IRQ, latched in mixer register 0x82 bit 2.
 */
static void mpu401_update_irq(BOOLEAN set)
{
    sb16_mpu_irq_update(set);
}

/* ================================================================== */
/* Receive queue                                                       */
/* ================================================================== */

static void mpu401_queue_byte(UINT8 data)
{
    /* Empty → non-empty is the interrupting edge: the chip has something
     * for the host.  86Box raises before the byte is stored; the order is
     * unobservable from the guest (both happen inside one port write) but
     * matching it costs nothing. */
    if (!mpu.queue_used) {
        mpu.irq_pending = TRUE;
        mpu401_update_irq(TRUE);
    }

    if (mpu.queue_used < MPU401_QUEUE_LEN) {
        UINT8 pos = (UINT8)((mpu.queue_pos + mpu.queue_used) % MPU401_QUEUE_LEN);
        mpu.queue[pos] = data;
        mpu.queue_used++;
    }
    /* Overflow drops the byte, as 86Box does.  A UART-mode card with no
     * MIDI input has no way to reach 32 queued bytes. */
}

static void mpu401_clear_queue(void)
{
    mpu.queue_used  = 0;
    mpu.queue_pos   = 0;
    mpu.irq_pending = FALSE;
    mpu401_update_irq(FALSE);
}

/* ================================================================== */
/* Reset                                                               */
/* ================================================================== */

/*
 * 86Box MPU401_Reset, minus everything that only exists in intelligent
 * mode (sequencer tracks, conductor, clock, channel reference tables).
 *
 * ★Reset leaves the chip in the NOMINALLY-INTELLIGENT state, not in UART
 * mode — including a reset issued while in UART mode.  That is what makes
 * the standard two-step init work: 0xFF puts a card of unknown state back
 * to a known one, then 0x3F selects UART.
 */
static void mpu401_do_reset(void)
{
    mpu401_midi_wire_reset();
    mpu.irq_pending = FALSE;
    mpu401_update_irq(FALSE);
    mpu.uart_mode = FALSE;
    mpu401_clear_queue();
}

static void mpu401_write_command(UINT8 val);

static void mpu401_reset_done(void *arg, UINT64 sched)
{
    (void)sched;
    (void)arg;

    /* One-shot: off the wheel before acting, so a command replayed below
     * can arm a fresh window (fdc.c fdc_timer_fire has the same shape). */
    if (mpu.reset_timer >= 0) {
        timer_unregister(mpu.reset_timer);
        mpu.reset_timer = -1;
    }
    mpu.reset_busy = FALSE;

    if (mpu.cmd_pending) {
        mpu401_write_command((UINT8)(mpu.cmd_pending - 1));
        mpu.cmd_pending = 0;
    }
}

static void mpu401_arm_reset_busy(void)
{
    if (mpu.reset_timer >= 0)
        timer_unregister(mpu.reset_timer);
    mpu.reset_busy  = TRUE;
    mpu.reset_timer = timer_register_bsp(mpu401_reset_done, NULL,
                                         MPU401_RESET_BUSY_US);
}

/* ================================================================== */
/* Register access                                                     */
/* ================================================================== */

/*
 * 86Box MPU401_ReadStatus, quirk included.
 *
 * ★The second test ASSIGNS rather than ORs, so an empty queue erases the
 * output-not-ready bit that a pending command just set.  Read literally:
 * "queue empty" (the common case) always answers 0xBF, and the busy bit
 * can only be seen while a byte is waiting AND a command is deferred.
 * That is what the oracle does and what a guest measures against it, so
 * it is reproduced rather than tidied — if it turns out to be wrong on
 * silicon, the fix belongs on both axes at once, with a datasheet cited
 * (feedback_reference_may_be_convenience_not_silicon).
 *
 * Bits 0-5 read high; only bits 6 and 7 carry meaning.
 */
static UINT8 mpu401_read_status(void)
{
    UINT8 ret = 0x00;

    if (mpu.cmd_pending)
        ret = MPU401_STAT_OUTPUT_NOT_READY;
    if (!mpu.queue_used)
        ret = MPU401_STAT_INPUT_NOT_READY;

    ret |= 0x3F;
    return ret;
}

/* 86Box MPU401_ReadRaiseIRQ: re-evaluate the line after a byte leaves the
 * queue.  Dropping and re-asserting (rather than leaving it up) is what
 * makes each remaining byte its own edge for an edge-triggered PIC. */
static void mpu401_read_raise_irq(void)
{
    mpu401_update_irq(FALSE);
    if (mpu.queue_used)
        mpu401_update_irq(TRUE);
}

/*
 * 86Box MPU401_ReadData, UART path.
 *
 * ★An EMPTY queue reads back 0xFE, not 0xFF and not the last byte: the
 * ACK is the register's idle content.  A driver that polls the data port
 * without checking the status bit therefore sees a plausible ACK, which
 * is precisely why the detection sequence has to look at the status
 * register (or at least issue the reset first).
 */
static UINT8 mpu401_read_data(void)
{
    UINT8 ret = MSG_MPU_ACK;

    if (mpu.queue_used) {
        ret = mpu.queue[mpu.queue_pos];
        mpu.queue_pos = (UINT8)((mpu.queue_pos + 1) % MPU401_QUEUE_LEN);
        mpu.queue_used--;
    }

    mpu401_read_raise_irq();
    return ret;
}

/*
 * 86Box MPU401_WriteCommand, reduced to the two commands a UART-only card
 * recognises.
 *
 * ★A command that arrives inside the reset-busy window is BOTH deferred
 * and (if legal now) executed immediately — 86Box stashes it and then
 * falls through rather than returning.  Faithfully odd; a driver that
 * respects the busy bit never triggers it.
 */
static void mpu401_write_command(UINT8 val)
{
    if (mpu.reset_busy)
        mpu.cmd_pending = (UINT16)val + 1;

    /* In UART mode the only command that exists is reset. */
    if (val != 0xFF && mpu.uart_mode)
        return;

    /* UART-only card: everything except 0x3F and 0xFF is swallowed with
     * no ACK, which is how a driver tells this block apart from a real
     * intelligent MPU-401 (snd_mpu401.c:389). */
    if (val != 0x3F && val != 0xFF)
        return;

    if (val == 0x3F) {                 /* enter UART mode */
        mpu401_queue_byte(MSG_MPU_ACK);
        mpu.uart_mode = TRUE;
        if (mpu401_trace())
            serial_print("[MPU401] UART mode\n");
        return;
    }

    /* val == 0xFF — reset. */
    BOOLEAN was_uart = mpu.uart_mode;
    mpu401_arm_reset_busy();
    mpu401_do_reset();

    /* ★No ACK when the reset came from UART mode.  Both 86Box and DOSBox
     * do this, and it is why detection code sends the reset twice: the
     * first one may land on a card already in UART mode and answer with
     * silence.  Reading the data port then yields the idle 0xFE anyway,
     * so a lax driver still "detects" the card — the difference is only
     * visible in the status register and in whether an IRQ fires. */
    if (was_uart) {
        if (mpu401_trace())
            serial_print("[MPU401] reset from UART — no ACK\n");
        return;
    }

    mpu401_queue_byte(MSG_MPU_ACK);
    if (mpu401_trace())
        serial_print("[MPU401] reset — ACK queued\n");
}

/* 86Box MPU401_WriteData, UART path: straight out to the MIDI wire.
 * 0xFF on the DATA port is a MIDI System Reset message, not a chip
 * command — it resets the downstream synth, not the MPU. */
static void mpu401_write_data(UINT8 val)
{
    mpu401_midi_out(val);
}

void mpu401_sb_midi_out(UINT8 b)
{
    mpu401_midi_out(b);
}

/* ================================================================== */
/* I/O port handlers                                                   */
/* ================================================================== */

/*
 * No lock.  Every entry point here runs on BSP: guest port I/O and the
 * reset-busy timer (registered _bsp).  The one shared thing we touch is
 * the SB16's IRQ state, and sb16_mpu_irq_update() takes the SB16 lock
 * itself.  Lock order is therefore mpu (none) → sb16, and the reverse
 * direction (SB16 mixer 0x84 write → mpu401_set_addr) takes no lock here,
 * so there is no cycle — see DESIGN-DEVICE-LOCKING.md.
 */
/* DBG_CLASSES=MPURATE: how often the guest touches this port, per second.
 * ★The question: Tyrian's slow scenes are slow with MIDI music and NOT with FM
 * (user, 2026-08-16), while removing the SYNTH changed nothing — so the cost is
 * the guest's port traffic, and every access here is a VM exit.  A counter says
 * whether that is tens or thousands per second; the MPU class would log each one
 * and change what it measures. */
static UINT64 mpurate_rd, mpurate_wr, mpurate_last_us;
static int mpurate_on(void)
{
    return debug_class_is_on(DBG_CLS_MPURATE);
}
static void mpurate_tick(BOOLEAN is_read)
{
    if (!mpurate_on()) return;
    if (is_read) mpurate_rd++; else mpurate_wr++;
    UINT64 now = tsc_to_us(tsc_now());
    if (mpurate_last_us == 0) { mpurate_last_us = now; return; }
    if (now - mpurate_last_us >= 2000000ULL) {
        UINT64 dt = now - mpurate_last_us;
        serial_printf("[MPU-RATE] reads=%d/s writes=%d/s (over %d ms)\n",
                      (INT64)(mpurate_rd * 1000000ULL / dt),
                      (INT64)(mpurate_wr * 1000000ULL / dt),
                      (INT64)(dt / 1000));
        mpurate_rd = mpurate_wr = 0;
        mpurate_last_us = now;
    }
}

static UINT8 mpu401_io_read(UINT16 port)
{
    mpurate_tick(TRUE);
    UINT8 ret = (port & 1) ? mpu401_read_status() : mpu401_read_data();
    if (mpu401_trace())
        serial_printf("[MPU401] in  %04x -> %02x\n", (INT64)port, (INT64)ret);
    return ret;
}

static void mpu401_io_write(UINT16 port, UINT8 val)
{
    mpurate_tick(FALSE);
    if (mpu401_trace())
        serial_printf("[MPU401] out %04x <- %02x\n", (INT64)port, (INT64)val);
    if (port & 1)
        mpu401_write_command(val);
    else
        mpu401_write_data(val);
}

/* ================================================================== */
/* Address decode                                                      */
/* ================================================================== */

void mpu401_set_addr(UINT16 addr)
{
    if (!mpu.present || mpu.addr == addr)
        return;

    if (mpu.addr) {
        ioport_set_read8 (mpu.addr,     NULL);
        ioport_set_write8(mpu.addr,     NULL);
        ioport_set_read8 (mpu.addr + 1, NULL);
        ioport_set_write8(mpu.addr + 1, NULL);
    }

    mpu.addr = addr;

    if (mpu.addr) {
        ioport_set_read8 (mpu.addr,     mpu401_io_read);
        ioport_set_write8(mpu.addr,     mpu401_io_write);
        ioport_set_read8 (mpu.addr + 1, mpu401_io_read);
        ioport_set_write8(mpu.addr + 1, mpu401_io_write);
    }

    serial_printf("[MPU401] window -> %04x\n", (INT64)mpu.addr);
}

UINT16 mpu401_get_addr(void)
{
    return mpu.addr;
}

void mpu401_debug_snap(UINT32 out[4])
{
    out[0] = mpu.addr;
    out[1] = mpu.uart_mode ? 1 : 0;
    out[2] = mpu.queue_used;
    out[3] = mpu.midi_out_bytes;
}

/* ================================================================== */
/* Initialization                                                      */
/* ================================================================== */

/* ================================================================== */
/* Snapshot support — payload v1                                       */
/*                                                                     */
/* The exchange schema is the PROGRAMMING MODEL, not our struct: both   */
/* axes can produce every field below from their own representation     */
/* (DESIGN-86BOX-SNAPSHOT.md D1).  86Box's mirror lives in              */
/* tools/86box/src/src/sound/snd_mpu401.c and carries the same          */
/* assertions, so changing one side alone stops compiling.              */
/*                                                                     */
/* Deliberately NOT carried:                                            */
/*   - the intelligent-mode sequencer (tracks, conductor, clock,        */
/*     channel reference tables).  86Box HAS those fields; on a         */
/*     UART-only card they are unreachable, so they are not state a     */
/*     guest can observe.  If an intelligent MPU-401 is ever modelled   */
/*     this becomes v2 rather than a silent extension.                  */
/*   - the MIDI output sink: it has no state (mpu401.h).                */
/* ================================================================== */

typedef struct {
    UINT8  present;      /* is there a chip on the card at all */
    UINT8  uart_mode;    /* 0 = nominally intelligent, 1 = UART */
    UINT16 addr;         /* decoded base; 0 = decoded nowhere */

    UINT8  queue_used;   /* receive-queue depth */
    UINT8  irq_pending;  /* the chip is asserting its request */
    UINT8  reset_busy;   /* the reset window is open */
    UINT8  reserved0;

    UINT16 cmd_pending;  /* deferred command + 1; 0 = none (86Box's encoding —
                          * it needs a zero and 0x00 is a legal command) */
    /* ★The busy window is a one-shot DEADLINE and lives only in the timer
     * wheel.  A payload that dropped it would resume a chip that is busy
     * forever (or, worse, one that silently never replays its deferred
     * command) — the in-flight-device-op hole
     * (project_snapshot_drops_inflight_device_ops).  Microseconds, so the
     * 16-bit field covers the ~891 µs window with two orders of margin. */
    UINT16 reset_remaining_us;

    /* Canonical receive queue: unread bytes left-aligned, in the order a
     * guest would read them out.  Neither side's ring representation is
     * neutral (we and 86Box both use pos/used, but the rotation differs
     * after wrap), so the sequence is what crosses. */
    UINT8  queue[MPU401_QUEUE_LEN];
} mpu401_snap_v1_t;

_Static_assert(sizeof(mpu401_snap_v1_t) == 44, "MPU-401 payload must be 44 bytes");


static UINT32 mpu401_snap_size_fn(void) { return (UINT32)sizeof(mpu401_snap_v1_t); }

/* CONFIG, not state: whether the card carries the block.  The window
 * address is NOT config — the guest moves it through mixer 0x84. */
static UINT32 mpu401_snap_fingerprint(void) { return mpu.present ? 1u : 0u; }

static void mpu401_snap_save(void *buf)
{
    mpu401_snap_v1_t *o = (mpu401_snap_v1_t *)buf;

    for (UINTN i = 0; i < sizeof(*o); i++) ((UINT8 *)o)[i] = 0;

    o->present     = mpu.present ? 1 : 0;
    o->uart_mode   = mpu.uart_mode ? 1 : 0;
    o->addr        = mpu.addr;
    o->queue_used  = mpu.queue_used;
    o->irq_pending = mpu.irq_pending ? 1 : 0;
    o->reset_busy  = mpu.reset_busy ? 1 : 0;
    o->cmd_pending = mpu.cmd_pending;

    UINT64 left = (mpu.reset_timer >= 0) ? timer_remaining_us(mpu.reset_timer) : 0;
    o->reset_remaining_us = (left > 0xFFFF) ? 0xFFFF : (UINT16)left;

    for (UINT8 i = 0; i < mpu.queue_used; i++)
        o->queue[i] = mpu.queue[(mpu.queue_pos + i) % MPU401_QUEUE_LEN];
}

static EFI_STATUS mpu401_snap_load(const void *buf, UINT32 size)
{
    const mpu401_snap_v1_t *in = (const mpu401_snap_v1_t *)buf;

    if (size != sizeof(*in))
        return EFI_INVALID_PARAMETER;

    /* Tear down what the running machine has before installing the saved
     * state: a live reset timer belonging to the replaced machine would
     * otherwise fire into the restored one
     * (feedback_a_load_must_clean_up_the_machine_it_replaces). */
    if (mpu.reset_timer >= 0) {
        timer_unregister(mpu.reset_timer);
        mpu.reset_timer = -1;
    }

    /* The window: go through set_addr so the ioport table follows.  It is
     * a no-op when the block is absent, which is the fingerprint's job to
     * have already caught. */
    mpu401_set_addr(in->addr);

    mpu.uart_mode   = in->uart_mode ? TRUE : FALSE;
    mpu.queue_used  = (in->queue_used > MPU401_QUEUE_LEN)
                          ? MPU401_QUEUE_LEN : in->queue_used;
    mpu.queue_pos   = 0;
    for (UINT8 i = 0; i < mpu.queue_used; i++)
        mpu.queue[i] = in->queue[i];

    mpu.irq_pending = in->irq_pending ? TRUE : FALSE;
    mpu.cmd_pending = in->cmd_pending;

    mpu.reset_busy  = in->reset_busy ? TRUE : FALSE;
    if (mpu.reset_busy) {
        UINT64 left = in->reset_remaining_us ? in->reset_remaining_us : 1;
        mpu.reset_timer = timer_register_bsp(mpu401_reset_done, NULL, left);
    }

    /* The interrupt is not raised here: mixer 0x82 and the PIC's IRR carry it through their own
     * modules.  The two do not always agree with irq_pending (a DSP reset clears 0x82 and leaves
     * it set), so raising from it would hand the guest a request it never had. */

    serial_printf("[MPU401] restored: addr=%04x uart=%d queue=%d busy=%d\n",
                  (INT64)mpu.addr, (INT64)mpu.uart_mode,
                  (INT64)mpu.queue_used, (INT64)mpu.reset_busy);
    return EFI_SUCCESS;
}

snapshot_device_ops_t mpu401_snap_ops = {
    .name        = "mpu401",
    .magic       = 0x2055504DU,    /* 'MPU ' */
    .version     = 1,
    .size        = mpu401_snap_size_fn,
    .fingerprint = mpu401_snap_fingerprint,
    .save        = mpu401_snap_save,
    .load        = mpu401_snap_load,
};

void mpu401_init(BOOLEAN enabled, UINT16 base)
{
    UINT16 want = enabled ? base : 0;

    /* Wipe first, then decode: mpu401_set_addr is the only thing that may
     * touch the ioport table, and it needs mpu.addr to describe reality. */
    for (UINTN i = 0; i < sizeof(mpu); i++)
        ((UINT8 *)&mpu)[i] = 0;
    mpu.reset_timer = -1;

    /* Power-on state = post-reset state, minus the ACK: a cold card has
     * not been asked for anything, so its queue is empty and its line is
     * down.  mpu401_do_reset() would poke the SB16's IRQ before the SB16
     * has finished initialising, so set the fields directly. */
    mpu.uart_mode = FALSE;

    if (!enabled) {
        serial_print("[MPU401] absent (base401 = none, or no Blaster) — mixer 0x84 "
                     "cannot bring it back\n");
        return;
    }

    mpu.present = TRUE;
    mpu401_set_addr(want);
    snapshot_register(&mpu401_snap_ops);
    /* §midi-state — 와이어 상태는 **독립 모듈**로 싣는다.
     * ★칩 페이로드에 끼워 버전을 올리면 «기존 스냅샷 자산이 통째로 거부» 된다
     * (엔진 규약: 네이티브 로드에서 모듈 버전 불일치 = 전체 reject.  실제로 한 번
     * 그렇게 깨뜨려 봤다).  독립 모듈이면 옛 파일엔 그 블록이 없을 뿐이고, 없으면
     * 그림자는 기본값 — 옛 자산이 그대로 살아 있다.
     * 칩 «다음» 에 등록하는 것이 중요하다: 저장/로드 순서가 등록 순서라, 복원
     * 바이트가 나갈 때 칩은 이미 서 있다. */
    midi_state_snapshot_register();
    serial_printf("[MPU401] UART-mode MIDI at %04x (SB16 IRQ, mixer 0x82 bit 2)\n",
                  (INT64)want);
}
