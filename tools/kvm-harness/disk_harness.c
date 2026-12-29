/*
 * tools/kvm-harness/disk_harness.c — phase-4 increment 4.7a:
 * kernel-block-device host-disk backend (src/host/disk_blockdev.c).
 *
 * Proves the §5.1 disk backend primitive in isolation, the same way kvm-pio /
 * kvm-mmio proved one mechanism each: open a Linux block device (or, for a
 * root-free run, a scratch file — pread/pwrite are identical syscalls either
 * way), and exercise 512-byte sector I/O through host_disk_attach_blockdev /
 * host_blockdev_read / host_blockdev_write.
 *
 *   Test 1 (always): a scratch file is sized, attached, and a known pattern is
 *                    written to a sector and read back byte-identical; an
 *                    out-of-range LBA is rejected.
 *   Test 2 (if argv[1]): attach the given path (block device or image) and read
 *                    LBA0, reporting the size and whether the 0x55AA boot
 *                    signature is present (read-only — never mutates it).
 *
 * Build & run:  make -C the VMM build (vmm.mk) run-hostdisk
 *               make -C the VMM build (vmm.mk) run-hostdisk DISK=/dev/loop0
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <stdarg.h>
#include "tools/host_disk.h"

/* host_disk.c diagnostics -> stdout (host_disk_stubs.c no longer defines these
 * so the same stub object can link into kvm-vmm, where vmm_test.c owns them). */
void serial_print(const char *s) { fputs(s, stdout); }
void serial_printf(const char *fmt, ...)
{ va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); }

static int g_fail;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  [PASS] %s\n", msg); } \
    else      { printf("  [FAIL] %s\n", msg); g_fail = 1; } \
} while (0)

/* Test 1 — scratch file round-trip (no root / no loop device required). */
static void test_scratch(void)
{
    printf("Test 1: scratch-file sector I/O\n");

    char path[] = "/tmp/os_adapter-hostdisk-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); g_fail = 1; return; }
    if (ftruncate(fd, 2 * 1024 * 1024) != 0) { perror("ftruncate"); g_fail = 1; close(fd); return; }
    close(fd);

    host_disk_t disk;
    EFI_STATUS s = host_disk_attach_blockdev(&disk, path);
    CHECK(!EFI_ERROR(s), "attach scratch device");
    CHECK(disk.type == HOST_DISK_BLOCKDEV, "type = HOST_DISK_BLOCKDEV");
    CHECK(disk.total_sectors == (2 * 1024 * 1024) / 512, "total_sectors = size/512");

    /* Write a known pattern to sector 5, read it back. */
    static UINT8 wbuf[512], rbuf[512];
    for (int i = 0; i < 512; i++) wbuf[i] = (UINT8)(i * 7 + 3);
    CHECK(!EFI_ERROR(host_blockdev_write(&disk, 5, 1, wbuf)), "write sector 5");
    memset(rbuf, 0, sizeof rbuf);
    CHECK(!EFI_ERROR(host_blockdev_read(&disk, 5, 1, rbuf)), "read sector 5");
    CHECK(memcmp(wbuf, rbuf, 512) == 0, "sector 5 round-trips byte-identical");

    /* Multi-sector span across sectors 10..13. */
    static UINT8 wbig[4 * 512], rbig[4 * 512];
    for (int i = 0; i < 4 * 512; i++) wbig[i] = (UINT8)(i ^ 0x5A);
    CHECK(!EFI_ERROR(host_blockdev_write(&disk, 10, 4, wbig)), "write sectors 10..13");
    memset(rbig, 0, sizeof rbig);
    CHECK(!EFI_ERROR(host_blockdev_read(&disk, 10, 4, rbig)), "read sectors 10..13");
    CHECK(memcmp(wbig, rbig, sizeof wbig) == 0, "4-sector span round-trips");

    /* Out-of-range LBA must be rejected, not silently truncated. */
    CHECK(EFI_ERROR(host_blockdev_read(&disk, disk.total_sectors, 1, rbuf)),
          "read past end is rejected");

    unlink(path);
}

/* Test 2 — read a real block device / image read-only. */
static void test_real(const char *path)
{
    printf("Test 2: attach %s (read-only)\n", path);

    host_disk_t disk;
    EFI_STATUS s = host_disk_attach_blockdev(&disk, path);
    if (EFI_ERROR(s)) { printf("  [FAIL] attach %s\n", path); g_fail = 1; return; }
    printf("  attached: %llu sectors (%llu MiB), block_size %u\n",
           (unsigned long long)disk.total_sectors,
           (unsigned long long)(disk.total_sectors / 2048), disk.block_size);

    static UINT8 lba0[512];
    CHECK(!EFI_ERROR(host_blockdev_read(&disk, 0, 1, lba0)), "read LBA0");
    int sig = (lba0[510] == 0x55 && lba0[511] == 0xAA);
    printf("  LBA0 boot signature 0x55AA: %s\n", sig ? "present" : "absent");
}

/* Test 3 — through the REAL src/tools/host_disk.c: register a block device in
 * the host_disk table, then exercise the cached/chunked read+write path and the
 * OS Adapter instance scan (4.7b).  Self-contained on a synthetic scratch disk;
 * if a real path is given, also register it and report what the scan found. */
static void test_through_host_disk(const char *real_path)
{
    printf("Test 3: through real host_disk.c (register + cached I/O + scan)\n");

    char path[] = "/tmp/os_adapter-hd3-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); g_fail = 1; return; }
    if (ftruncate(fd, 2 * 1024 * 1024) != 0) { perror("ftruncate"); g_fail = 1; close(fd); return; }
    close(fd);

    host_disk_t *d = host_disk_register_blockdev(path);
    CHECK(d != NULL, "host_disk_register_blockdev");
    CHECK(host_disk_count() == 1, "host_disk_count() == 1");
    CHECK(host_disk_get(0) == d, "host_disk_get(0) returns it");
    if (d) CHECK(d->type == HOST_DISK_BLOCKDEV, "table entry type = BLOCKDEV");

    if (d) {
        /* Write a boot signature through the cached write path, read it back
         * through the cached read path — exercises host_disk_write/read +
         * cache coherence, not just the raw backend. */
        static UINT8 s0[512];
        memset(s0, 0, sizeof s0);
        s0[0] = 0xEB; s0[510] = 0x55; s0[511] = 0xAA;
        CHECK(!EFI_ERROR(host_disk_write(d, 0, 1, s0)), "host_disk_write LBA0");
        static UINT8 r0[512];
        memset(r0, 0, sizeof r0);
        CHECK(!EFI_ERROR(host_disk_read(d, 0, 1, r0)), "host_disk_read LBA0 (cached)");
        CHECK(r0[510] == 0x55 && r0[511] == 0xAA, "cached read sees written boot signature");
        /* Multi-sector chunked read straddling the cache window. */
        static UINT8 big[64 * 512];
        CHECK(!EFI_ERROR(host_disk_read(d, 1, 64, big)), "chunked read sectors 1..64");
    }
    unlink(path);

    if (real_path) {
        host_disk_t *rd = host_disk_register_blockdev(real_path);
        if (!rd) { printf("  [FAIL] register real %s\n", real_path); g_fail = 1; return; }
        printf("  real %s: %llu sectors, is_gpt=%d, instances=%u, is_host_disk=%d\n",
               real_path, (unsigned long long)rd->total_sectors,
               rd->is_gpt, (unsigned)rd->instance_count, rd->is_host_disk);
        static UINT8 lba0[512];
        CHECK(!EFI_ERROR(host_disk_read(rd, 0, 1, lba0)), "host_disk_read LBA0 of real image");
        CHECK(lba0[510] == 0x55 && lba0[511] == 0xAA, "real image boot signature via host_disk_read");
    }
}

int main(int argc, char **argv)
{
    test_scratch();
    if (argc > 1) test_real(argv[1]);
    test_through_host_disk(argc > 1 ? argv[1] : NULL);

    printf("\nRESULT: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
