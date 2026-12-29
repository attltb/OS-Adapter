#ifndef DEV_PIC_H
#define DEV_PIC_H

#include <efi.h>

/* ================================================================== */
/* Virtual 8259A PIC (dual: master + slave)                           */
/*                                                                     */
/* Internal state is private to pic.c.  All external interaction goes  */
/* through the functions below or via I/O ports 0x20-0x21, 0xA0-0xA1. */
/* ================================================================== */

/* Initialize PIC with standard PC defaults (master=0x08, slave=0x70) */
void pic_init(void);

/* Register PIC ports with the I/O dispatcher */
void pic_ioport_init(void);

/* Latch a single edge-triggered interrupt event.
 *
 * Unconditionally sets the IRR bit (real-HW IR latch: new edge sets
 * IRR independent of ISR state).  Use for queue-driven sources whose
 * subsequent spark represents new data the guest must receive after
 * EOI: i8042 kbd/aux chain, FDC command complete, IDE command
 * complete, SB16 DMA complete, NIC RX, COM/LPT, USB IRQs.
 *
 * For periodic sources subject to host-side catch-up cascade (PIT
 * ch0_fire, RTC periodic/second tick) use pic_spark_irq_coalesce()
 * instead — while the vector is in service it keeps one latched edge
 * and drops the rest, as the 8259's one-bit IRR does. */
void pic_spark_irq(UINT8 irq);
/* Re-latch a LEVEL condition that a restored device holds (e.g. KBC OBF full ⇒
 * INT asserted).  Bypasses the snapshot-load freeze on purpose — see pic.c. */
void pic_spark_irq_restore(UINT8 irq);

/* Coalescing variant of pic_spark_irq.  While the vector is in service
 * (ISR.bit set) the first new edge is latched in IRR and delivered after
 * EOI; further edges are dropped (IRR is one bit).  Use only for periodic
 * sources whose timer-tick catch-up loop sparks them several times per
 * guest period. */
void pic_spark_irq_coalesce(UINT8 irq);

/* Assert a level-triggered IRQ line (drive line high).
 *
 * Sets IRR and remembers that the line is currently high.  Pair with
 * pic_lower_irq() when the device deasserts.  Intended for PCI INTx
 * routing and any device that models its IRQ as a held state rather
 * than a pulse.  ISA edge devices should use pic_spark_irq() instead. */
void pic_raise_irq(UINT8 irq);

/* Deassert a level-triggered IRQ line (drive line low).
 *
 * Clears IRR for level-triggered IRQs.  For edge-triggered IRQs (the
 * default for ISA), IRR stays set until serviced — use pic_spark_irq()
 * instead of raise/lower pairs for those. */
void pic_lower_irq(UINT8 irq);

/* Drop a PENDING latch for a line whose device has deasserted its interrupt.
 *
 * pic_lower_irq() models the wire going low and — faithfully to a real 8259 —
 * leaves IRR set for an edge-configured input.  Some devices instead specify
 * that a host action REVOKES an interrupt that has not been taken yet.  ATA is
 * the canonical case: the drive negates INTRQ when the host reads the Status
 * register, which is precisely why a separate Alternate Status register exists
 * (reading THAT must not negate it).
 *
 * Without this, an interrupt raised while the line is masked survives in IRR
 * and is delivered at the next unmask — the guest then services a completion
 * that already happened, against a device that has since started a new command.
 * Both references model the revoke: Bochs DEV_pic_lower_irq at harddrv.cc:1085,
 * 86Box picint_common(..., set=0) via ide_irq()/ide_irq_update(). */
void pic_clear_pending_irq(UINT8 irq);

/* Programmed latch (TRAP 의 irq<N> 액션): drive one IRQ through the same entry the
 * real device uses, bypassing the snapshot-load freeze (see pic.c). */
void pic_inject_irq(UINT8 irq);

/* Check if an IRQ is masked */
BOOLEAN pic_irq_masked(UINT8 irq);

/* Check if any unmasked IRQ is pending (no side effects). */
BOOLEAN pic_has_pending(void);
/* §inj-nowin — as pic_has_pending, but the IRR bit of `vec` (just injected, ACK deferred) does not count */
BOOLEAN pic_has_pending_except(int vec);
/* §time-fidelity — IRQ0 edges raised · finally lost (running totals; the Hybrid decision diffs them per tick) */
void pic_irq0_fidelity(UINT64 *raised, UINT64 *lost);
UINT64 pic_irq0_merged(void);   /* §irq-keepup */
/* §pit-reinject — on where guest time is the wall clock (HV · Hybrid) and HV_PIT_REINJECT ≠ 0.  The local APIC
 * keeps its timer backlog under the same switch (lapic.c · A4). */
BOOLEAN pit_reinject_on(void);

/* Get the highest priority pending (unmasked) IRQ, or -1 if none.
 * Returns the vector number to inject. Sets ISR bit. */
int pic_get_pending_vector(void);

/* Read-only: the vector pic_get_pending_vector() WOULD grant, without ACKing
 * (no IRR→ISR move).  Plus the deferred ACK for that vector once delivery is
 * confirmed.  For the KVM userspace-irqchip backend (asynchronous delivery) —
 * see pic.c.  Synchronous backends use pic_get_pending_vector. */
int  pic_peek_pending_vector(void);
void pic_ack_vector(int vec);

/* Map an injected vector back to its IRQ line (0-15), or -1 if out of range.
 * Device diagnostics (i8042 inject-race note) use it to spot a mouse IRQ12. */
int  pic_vector_to_irq(UINT8 vec);

/* Undo a pic_get_pending_vector() ACK (ISR→IRR) so the line re-delivers.
 * For the JIT's PM vectoring: ACK to learn the vector, restore if the
 * gate turns out unmodelable and the VM step must deliver instead. */
void pic_unget_vector(int vec);

/* Raw in-memory save/restore of the full PIC state (both chips: IRR/ISR/IMR/
 * ELCR/line level/ICW progress + the irq-dirty flag).  Used by the IRQ-aware
 * differential oracle to re-run an interrupt delivery from a byte-identical PIC
 * environment on both the JIT and VM side.  Buffer must be
 * >= pic_state_bytes().  POD copy — no serialization. */
UINTN pic_state_bytes(void);
void  pic_state_capture(void *buf);
void  pic_state_restore(const void *buf);

/* Send EOI for a specific IRQ (clear ISR bit) */
void pic_eoi(UINT8 irq);

/* ELCR (Edge/Level Control Register) — used by PIIX3 ISA bridge.
 * chip: 0 = master (IRQ 0-7), 1 = slave (IRQ 8-15).
 * IRQs 0, 1, 2, 8, 13 are always edge-triggered (writes to those bits ignored). */
void  pic_set_elcr(UINT8 chip, UINT8 value);
UINT8 pic_get_elcr(UINT8 chip);

/* Debug accessor: {m.irr,m.isr,m.imr,s.irr,s.isr,s.imr} (racy read) */
void pic_debug_state(UINT8 out[6]);

/* Debug accessor: IRQ0 latch count = a ~55 ms coarse clock for stamping
 * cross-device trace lines onto one timeline (racy read). */
UINT32 pic_debug_tick(void);

/* §merge-loss — 합치기 없는(queue-driven) 소스에서 «이미 서 있는 IRR 비트에 다시
 * 올린» 횟수.  IRR 은 선당 한 비트이므로 그 수만큼 게스트가 **못 본 사건**이다.
 * 합치는 소스(PIT/RTC)의 병합은 설계이므로 세지 않는다.  0 이 아니면 그 선의
 * 상류가 엣지를 버스트로 쏟고 있다는 뜻이다 (racy read). */
UINT32 pic_merge_lost(UINT8 irq);

/* Debug accessor: lifetime IRR-latch count per line 0-15 (racy read). */
void pic_debug_raise_counts(UINT32 out[16]);

/* Debug: dump the IRQ lifecycle ring (RAISE/INJECT/EOI) — wedge diagnostics. */
void pic_irq_ring_dump(void);

/* Snapshot save/load is handled internally via snapshot_register().    *
 * Module owns the wire format — no public buffer API.                  */

/* Test support: read vector base (used only by BIOS tests in vm.c) */
UINT8 pic_master_vector_base(void);
UINT8 pic_slave_vector_base(void);

/* ================================================================== */
/* IRQ-deliverability dirty flag                                       */
/*                                                                     */
/* Set (from any CPU) at the PIC choke points where a guest IRQ may     */
/* have become injectable: an IRR raise (pic_raise_irq / pic_spark_irq  */
/* / pic_spark_irq_coalesce) or a PIC port write (EOI / IMR unmask /    */
/* OCW / ICW via pic_io_write).  The BSP run loop consumes it before    */
/* each VMRUN and only then re-evaluates injection.                     */
/*                                                                     */
/* Why a source-level flag and not a per-exit / per-port test: a single */
/* device port carries both IRQ-raising and non-raising accesses (e.g.  */
/* SB16 DSP port 0x22C: 0x14 single-cycle completes → raise, but most   */
/* bytes are mixer/sample writes → no raise).  Classifying by exit      */
/* reason or port number cannot tell them apart; the handler that       */
/* actually raises does.  So a VGA/MMIO storm (no PIC touch) or a SB16  */
/* mixer/sample storm leaves the flag clear and the run loop skips the  */
/* dispatch entirely — only a genuine raise / EOI / mask change costs.  */
/* Seeded to 1 so the first VMRUN always dispatches. */
extern volatile UINT32 __pic_irq_dirty;

static inline void pic_mark_irq_dirty(void)
{
    __atomic_store_n(&__pic_irq_dirty, 1u, __ATOMIC_RELEASE);
}

/* Atomic test-and-clear — racing with a concurrent set from an AP just
 * re-sets the flag, caught on the next loop iteration. */
static inline BOOLEAN pic_consume_irq_dirty(void)
{
    return __atomic_exchange_n(&__pic_irq_dirty, 0u, __ATOMIC_ACQ_REL) != 0u;
}


/* Audio-diag dump: leading u32 lifetime-count + PIC_RING_SZ {ev,irq,mirr,misr}. */
UINT32 pic_copy_ring(void *dst, UINT32 cap);

#endif /* DEV_PIC_H */
