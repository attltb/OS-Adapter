/*
 * lock.h — guest-device serialization lock (KVM dev-box / pivot).
 *
 * The VMM is MULTI-threaded: the vCPU thread services VMEXITs (port I/O →
 * i8042 / PIC / PIT / 8237 / SB16), while worker threads mutate the SAME
 * device state (timerfd → PIT IRQ0 / typematic; SDL/evdev input → i8042 drain
 * → IRQ1; audio_tick → SB16 DMA consume).  Those concurrent mutations race
 * with no synchronization — observed as corrupted PIC IRR/ISR or i8042 OBF
 * under rapid input (the keyboard wedge/storm), and the SB16↔8237 stale-channel
 * race.
 *
 * CURRENT mechanism (coarse, opt-in): one process-wide RECURSIVE mutex backs
 * every lock_acquire/release site (recursive because the sites nest — an i8042
 * drain critical section calls pic_spark_irq, itself a critical section).  The
 * lock_t argument is vestigial (a leftover from the retired bare-metal build,
 * which stored saved RFLAGS in it); here every site shares the one global mutex.
 *
 * Always OFF (no-op): kvm_lock_enabled stays 0 — see dev_lock.c for why it is
 * not safe to turn on over the per-device locks.
 *
 * ★ Being replaced (cluster B redesign): per-device ownership + fine-grained
 * locks — each device (PIC / i8042 / 8237 / SB16 / VGA) gets a clear owner
 * thread and only the genuinely-shared edges take a lock.  Until that lands,
 * the lock_acquire/release sites mark the critical sections to migrate.
 */
#ifndef LOCK_H
#define LOCK_H

#include <efi.h>
#include <pthread.h>

typedef struct { UINTN flags; } lock_t;   /* vestigial — see header comment */

extern pthread_mutex_t kvm_guest_lock;   /* single process-wide recursive mutex */
extern int kvm_lock_enabled;             /* always 0 (dev_lock.c) */

static inline void _lock_acquire_shim(lock_t *lk)
{
    (void)lk;
    if (kvm_lock_enabled) pthread_mutex_lock(&kvm_guest_lock);
}
static inline void _lock_release_shim(lock_t *lk)
{
    (void)lk;
    if (kvm_lock_enabled) pthread_mutex_unlock(&kvm_guest_lock);
}

#define lock_acquire(lk)  _lock_acquire_shim((lk))
#define lock_release(lk)  _lock_release_shim((lk))

#endif /* LOCK_H */
