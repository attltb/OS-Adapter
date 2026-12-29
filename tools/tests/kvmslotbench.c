/* kvmslotbench — what does one A20-style slot flip actually cost?
 *
 * DESIGN-A20.md D4 option (a): keep [0x100000,0x110000) as its own memslot and,
 * on every A20 toggle, repoint its userspace_addr between the identity backing
 * and the 1 MB wrap (guest_mem_base + 0).  Two things must hold:
 *   1. KVM must ACCEPT a change of userspace_addr alone (same gpa, same size).
 *      If it does not, the flip costs delete+create instead of one ioctl.
 *   2. It must be cheap enough for ~57k flips per boot (measured toggle rate).
 *
 * This is the FLOOR: no vCPU has run, so there are no SPTEs to zap.  The in-situ
 * cost in a live guest is >= this.
 */
#include <fcntl.h>
#include <linux/kvm.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define RAM_SIZE   (128ull << 20)
#define HMA_GPA    0x100000ull
#define HMA_SIZE   0x10000ull
#define ITERS      20000

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

int main(void)
{
    int kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvm < 0) { perror("open /dev/kvm"); return 1; }
    int vm = ioctl(kvm, KVM_CREATE_VM, 0);
    if (vm < 0) { perror("KVM_CREATE_VM"); return 1; }

    void *mem = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem == MAP_FAILED) { perror("mmap"); return 1; }

    /* Slot 0: low RAM below the HMA window.  Slot 1: the HMA window itself. */
    struct kvm_userspace_memory_region low = {
        .slot = 0, .guest_phys_addr = 0, .memory_size = HMA_GPA,
        .userspace_addr = (uint64_t)(uintptr_t)mem,
    };
    if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &low) < 0) { perror("slot0"); return 1; }

    struct kvm_userspace_memory_region hma = {
        .slot = 1, .guest_phys_addr = HMA_GPA, .memory_size = HMA_SIZE,
        .userspace_addr = (uint64_t)(uintptr_t)mem + HMA_GPA,   /* identity = A20 open */
    };
    if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &hma) < 0) { perror("slot1"); return 1; }

    /* 1. Does a userspace_addr-only change succeed at all? */
    hma.userspace_addr = (uint64_t)(uintptr_t)mem;               /* wrap = A20 closed */
    int one_ioctl_ok = (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &hma) == 0);
    printf("userspace_addr-only change: %s\n", one_ioctl_ok ? "ACCEPTED" : "REJECTED (EINVAL)");
    if (!one_ioctl_ok) {
        /* Fall back to the only legal form: delete the slot, then re-create it
         * with the other backing.  Two ioctls per A20 toggle. */
        struct kvm_userspace_memory_region del = { .slot = 1 };
        uint64_t d0 = now_ns();
        for (int i = 0; i < ITERS; i++) {
            if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &del) < 0) { perror("del"); return 1; }
            hma.userspace_addr = (uint64_t)(uintptr_t)mem + ((i & 1) ? HMA_GPA : 0);
            if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &hma) < 0) { perror("create"); return 1; }
        }
        uint64_t d1 = now_ns();
        double per = (double)(d1 - d0) / ITERS;
        printf("delete+create flips=%d  total=%.1f ms  per-flip=%.2f us\n",
               ITERS, (double)(d1 - d0) / 1e6, per / 1000.0);
        printf("projected for 57,344 toggles/boot: %.2f s\n", per * 57344.0 / 1e9);
        return 0;
    }

    /* 2. What does it cost?  Alternate the two backings, as A20 would. */
    uint64_t t0 = now_ns();
    for (int i = 0; i < ITERS; i++) {
        hma.userspace_addr = (uint64_t)(uintptr_t)mem + ((i & 1) ? HMA_GPA : 0);
        if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &hma) < 0) { perror("flip"); return 1; }
    }
    uint64_t t1 = now_ns();

    double per = (double)(t1 - t0) / ITERS;
    printf("flips=%d  total=%.1f ms  per-flip=%.2f us\n",
           ITERS, (double)(t1 - t0) / 1e6, per / 1000.0);
    printf("projected for 57,344 toggles/boot: %.2f s\n", per * 57344.0 / 1e9);
    return 0;
}
