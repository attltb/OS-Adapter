/*
 * dev_lock.c — the guest-device serialization lock (storage + init).
 *
 * Single process-wide RECURSIVE mutex backing every lock_acquire/release site:
 * the vCPU thread (VMEXIT servicing) and the worker threads (timerfd PIT/
 * typematic ticks, input drain) mutate the same PIC / i8042 / PIT state, so they
 * must serialize.  Recursive because the sites nest (i8042 critical section ->
 * pic_spark_irq).  The lock.h shim (src/host/shim/lock.h) externs these and
 * wraps them in the lock_acquire/release inlines.
 *
 * This is a guest-device concern, so it lives guest-side — NOT in the KVM
 * facility backend (kvm.c), which knows nothing of the PIC/i8042/PIT it guards.
 *
 * Always OFF, with no switch to turn it on: the cross-device
 * design (docs/device/DESIGN-DEVICE-LOCKING.md) replaced this with per-device
 * mutexes — PIC / i8042 / SB16 / 8237 / pcspk / CMOS already route their
 * lock_acquire to their own lock.  Turning the global one on over that mix
 * could order it both ways around a device lock (cdda: global→pic; a
 * debug_printf inside pic_mtx: pic→global).  The remaining global sites are
 * markers for the last migration step (cdda), after which this file, the
 * mutex and the shim gate go.
 */
#include <pthread.h>

pthread_mutex_t kvm_guest_lock;
int kvm_lock_enabled = 0;

__attribute__((constructor))
static void dev_lock_init(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&kvm_guest_lock, &a);
    pthread_mutexattr_destroy(&a);
}
